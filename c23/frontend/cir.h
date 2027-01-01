#ifndef AIR_C23_CIR_H
#  define AIR_C23_CIR_H

#  include "fe.h"
#  include "air/features.h"
#  include "bit_intrinsics.h"
#  include "overflow_builtin.h"
#  include <stdlib.h>
#  include <string.h>

/* C's typed value/control-flow IR. IDs are local to a function and 1-based.
   Locals are explicit memory; scalar instruction results are immutable.
   Backends receive this schema, not C expression/statement trees. */
typedef unsigned CirId;
typedef enum { CIR_VOID, CIR_INT, CIR_FLOAT, CIR_PTR, CIR_AGG } CirKind;
enum {
  CIR_ABI_X87 = 3, CIR_ABI_COMPLEX_X87 = 7, CIR_ABI_SSE128 = 16,
  CIR_ABI_AVX256 = 32, CIR_ABI_ZMM512 = 64
}; /* whole-object classes */
enum {
  CIR_UNSIGNED = 1, CIR_VOLATILE = 2, CIR_ATOMIC = 4, CIR_BOOL = 8,
  CIR_BY_MEMORY = 16, CIR_SEG_FS = 32, CIR_SEG_GS = 64, CIR_SEG_MASK = 96,
  CIR_BFLOAT16 = 128
};
/* Pack small enum/flag fields before 32-bit sizes so CirType fits in 16 bytes. */
typedef struct {
  uint8_t kind, flags, abi; /* CirKind, CIR_* flags, packed SysV eightbytes or CIR_ABI marker */
  unsigned bits, size, align;
} CirType;
/* Exact type/layout identity, including ABI class and access qualifiers.
 * Do not substitute for weaker, deliberately representation-only tests. */
static inline bool cir_type_identical(CirType a,CirType b) {
  return a.kind == b.kind && a.bits == b.bits && a.flags == b.flags &&
  a.abi == b.abi && a.align == b.align && a.size == b.size;
}
/* Aggregate convention: a CIR_AGG value is the *address* of an object of
 * that type (a home), not the object itself. Aggregate parameters carry the
 * address of the caller's object, aggregate call results and returns carry
 * the address of the result home (the hidden sret pointer, owned by the
 * callee's frame and valid until it returns), and CIR_COPY, aggregate
 * CIR_LOAD/CIR_STORE use these values as their address operands. The AGG
 * CirType describes the pointee (size/align/abi), so consumers must treat it
 * as an address wherever an address is expected. */

typedef enum {
  CIR_PARAM, CIR_CONST, CIR_FCONST, CIR_LOCAL, CIR_SYMBOL, CIR_LOAD, CIR_STORE,
  CIR_COPY, CIR_CAST, CIR_ADD, CIR_SUB, CIR_MUL, CIR_DIV, CIR_MOD, CIR_SHL,
  CIR_SHR, CIR_AND, CIR_OR, CIR_XOR, CIR_NEG, CIR_BNOT, CIR_EQ, CIR_NE, CIR_LT,
  CIR_LE, CIR_GT, CIR_GE, CIR_PTRADD, CIR_CALL, CIR_JUMP, CIR_BRANCH,
  CIR_RETURN, CIR_UNREACHABLE, CIR_ASM, CIR_BIT_INTRINSIC, CIR_VA_START,
  CIR_VA_COPY, CIR_VA_END, CIR_VA_ARG, CIR_STACK_SAVE, CIR_STACK_RESTORE,
  CIR_VLA_ALLOC, CIR_ATOMIC_OP, CIR_TLS_ADDR, CIR_OVERFLOW, CIR_LABEL_MARK,
  CIR_LABEL_ADDR, CIR_INDIRECT_JUMP, CIR_FRAME_ADDRESS, CIR_RETURN_ADDRESS,
  CIR_ALLOCA, CIR_SWITCH, CIR_VECTOR_CMP, CIR_VECTOR_MOVEMASK,
  CIR_VECTOR_SHR_BYTES, CIR_X64_CRC32, CIR_GNU_SETJMP, CIR_GNU_LONGJMP,
  CIR_VECTOR_BITWISE, CIR_X64_BMI, CIR_VECTOR_MOVNTDQ, CIR_X64_PAUSE,
  /* Source __builtin_unreachable (UB on execution), not a genuine trap.
     Appended internal code; no existing opcode IDs or serialized formats change. */
  CIR_SOURCE_UNREACHABLE, CIR_PREFETCH, /* a=pointer; imm=(rw << 2) | locality; no result */
  CIR_VECTOR_LANE, /* id: CIR_AGG(16|32B); a,b=vec; imm=AirVecLaneOp, hi=elem_bytes|(imm8<<8) */
  CIR_VECTOR_SPLAT, /* id: CIR_AGG(16|32B); a=scalar; imm=elem_bytes */
  CIR_VECTOR_MEM, /* load: id!=0,a=ptr,b=0; store: id=0,a=ptr,b=vec,hi=bytes; imm=aligned */
  CIR_VECTOR_BLENDV, /* id: CIR_AGG(32B); a,b=vec, call->args[0]=mask, subop=elem_bytes */
  CIR_SELECT /* id: scalar/ptr; a=true, b=false, yes=cond; subop controls branch policy */
} CirOp;

typedef enum {
  C_ATOMIC_LOAD, C_ATOMIC_EXCHANGE, C_ATOMIC_COMPARE, C_ATOMIC_ADD,
  C_ATOMIC_SUB, C_ATOMIC_AND, C_ATOMIC_OR, C_ATOMIC_XOR, C_ATOMIC_THREAD_FENCE,
  C_ATOMIC_SIGNAL_FENCE,
} CirAtomic;

typedef struct {
  const char *name, *constraint, *fixed_register;
  const char *symbol;
  int64_t addend; /* optional link-time immediate */
  CirType type;
  CirId value, address; /* lvalue address OR already evaluated primitive value */
  bool output, integer_const, stack_pointer; /* direct %rsp only; no C object home */
  uint64_t imm;
} CirAsmOperand;
typedef struct {
  const char *text;
  bool extended, is_volatile;
  CirAsmOperand *ops;
  size_t nops;
  Strs clobbers, labels;
  Strs label_spellings; /* source spellings for %l[name], not CIR branch identities */
  unsigned serial; /* unique per statement in the assembly TU for %= */
} CirAsm;

typedef struct {
  uint64_t key, span; /* Signed word order; unsigned distance through last key. */
  CirId target;
} CirSwitchCase;
typedef struct {
  CirId fallback;
  size_t count;
  const CirSwitchCase *cases;
} CirSwitch;
static inline uint64_t cir_switch_order(uint64_t key) {
  return key ^ (UINT64_C(1) << 63);
}

enum {
  CIR_CALL_RETURNS_TWICE = 1, CIR_CALL_VARIADIC = 2, CIR_CALL_MS_ABI = 4,
  CIR_CALL_PRIVATE_DIRECT = 8, CIR_CALL_LTO_CANDIDATE = 16,
  CIR_CALL_PRESERVE_NONE = 128, /* typed six-GPR AMD64 edge */
  CIR_CALL_MUSTTAIL = 64, /* required native transfer, not a heuristic */
  CIR_CALL_NO_PROTOTYPE = 32, /* LLVM validation: not a C23 (...) prototype */
};

/* Call operands are kept out of CirInst so the common instruction record stays
   one 64-byte cacheline; zero-argument calls need no CirCall allocation. */
typedef struct {
  CirId *args; /* call argument IDs, source order; a = callee for indirect calls */
  CirType *arg_types; /* source argument types; aggregate IDs carry addresses */
  unsigned nargs, nfixed; /* source-language fixed prefix for a variadic call */
  bool native_ieee_fma; /* transient opt-in; explicit builtin serializes as libm */
  bool source_cold; /* direct GNU cold callee, not an effect, never serialized */
  bool contracted_expression; /* ordinary expression; requires native FMA, never libm */
  uint32_t llvm_shape_index; /* LLVM-only side table, 1-based; uses LP64 padding */
} CirCall;

/* CIR_SELECT's historic subop zero is the explicit branchless intrinsic.
 * Ordinary selects may leave profitability to the target cost model,
 * reusing already-evaluated operands. */
enum { CIR_SELECT_BRANCHLESS = 0, CIR_SELECT_COSTED = 1 };

/* Native source-only fact on the exact CIR_ADD of a guarded u32 unit step.
 * Not a serialized CIR flag; AIR receives its existing typed NUW flag. */
enum { CIR_ADD_GUARDED_U32_NUW = 1 };

/* Keep CirInst within one 64-byte cacheline (align 8, no long double padding):
   CIR_FCONST stores raw IEEE/10B x87 bits in imm/hi, and op-specific payloads
   share the trailing 16-byte union. */
/* Declaration-level escape/scalar classification preserved on CIR_LOCAL.subop
 * (source-only metadata, zero struct growth on 64-byte CirInst). */
enum {
  CIR_LOCAL_NO_ESCAPE = 1u << 0, /* AST proved: address never taken / never escapes */
  CIR_LOCAL_SCALAR = 1u << 1, /* AST proved: exact-width non-volatile/atomic scalar */
  CIR_LOCAL_SINGLE_DEF = 1u << 2, /* AST proved: never mutated after initializer */
  CIR_LOCAL_ADDR_TAKEN = 1u << 3, /* AST proved: address taken / escaped */
  CIR_LOCAL_PLAIN_RECORD = 1u << 4, /* No volatile, atomic or segmented subobjects. */
  CIR_LOCAL_SROA_COPY_OUT = 1u << 5, /* Scoped SSA may consider a non-entry scalar version. */
  CIR_LOCAL_PLAIN_WORD_RECORD = 1u << 6, /* Candidate for exact initialized word copies. */
  CIR_LOCAL_SAN_SCOPE = 1u << 7, /* Source declaration, not a compiler-created temporary. */
};

/* Metadata flags carried on CIR_SYMBOL.subop / CIR_TLS_ADDR.subop (zero struct growth). */
enum {
  CIR_SYM_FUNC = 1u << 0, /* CIR_SYMBOL: non-weak ordinary SysV C function symbol */
  CIR_TLS_LOCAL_DEF = 1u << 0, /* CIR_TLS_ADDR: TU-local / hidden / defined non-weak TLS object */
};

typedef struct {
  SrcLoc loc; /* 16 B */
  CirType type; /* 16 B: result type, or stored/copied type for STORE/COPY */
  CirId id, a, b; /* 12 B: inputs are value IDs; unused operands zero */
  uint8_t op; /*  1 B: CirOp */
  uint8_t subop; /*  1 B: CIR_OVERFLOW sub-op or CIR_CALL LTO signature low byte */
  uint8_t call_flags; /*  1 B: CIR_CALL_* flags */
  uint8_t lto_sig_hi; /*  1 B: CIR_CALL LTO signature high byte */
  union { /* 16 B op-specific payload */
    struct {
      CirId yes, no;
      uint16_t source_truth;
    }; /* JUMP, BRANCH, LABEL_ADDR */
    struct {
      uint64_t imm, hi;
    }; /* CONST, FCONST, LOCAL, PARAM, VLA_ALLOC, BIT_INTRINSIC, FRAME/RETURN_ADDRESS, ATOMIC_OP; LOAD/STORE source alias class (imm) */
    struct {
      const char *sym;
      union {
        const CirCall *call;
        uint64_t sym_imm;
      };
    }; /* SYMBOL, TLS_ADDR, LABEL_MARK, CALL, OVERFLOW */
    const CirType *va_type; /* VA_ARG: out-of-line requested object type */
    CirAsm *asm_data; /* ASM */
    const CirSwitch *dispatch; /* SWITCH */
  };
} CirInst;

static inline const char *cir_symbol(const CirInst *i) {
  return (i->op==CIR_SYMBOL||i->op==CIR_TLS_ADDR||
          i->op==CIR_LABEL_MARK||i->op==CIR_CALL) ? i->sym : NULL;
}
static inline bool cir_opaque_memory_barrier(const CirInst *i) {
  return i->op == CIR_ASM || i->op == CIR_X64_PAUSE;
}
static inline CirAsm *cir_assembly(const CirInst *i) {
  return i->op == CIR_ASM ? i->asm_data : NULL;
}
static inline size_t cir_nargs(const CirInst *i) {
  if (i->op==CIR_CALL||i->op==CIR_OVERFLOW||i->op==CIR_VECTOR_BLENDV)return i->call
      ? i->call->nargs : 0;
  if (i->op==CIR_ATOMIC_OP&&i->imm==C_ATOMIC_COMPARE&&i->hi)return 1;
  return 0;
}
static inline CirId cir_arg(const CirInst *i,size_t n) {
  return i->op == CIR_ATOMIC_OP ? (CirId)i->hi : i->call->args[n];
}
static inline const CirId *cir_args(const CirInst *i) {
  return (i->op==CIR_CALL||i->op==CIR_OVERFLOW||i->op==CIR_VECTOR_BLENDV)
      && i->call ? i->call->args : NULL;
}
static inline const CirType *cir_arg_types(const CirInst *i) {
  return (i->op==CIR_CALL||i->op==CIR_OVERFLOW||i->op==CIR_VECTOR_BLENDV)
      && i->call ? i->call->arg_types : NULL;
}
static inline size_t cir_nfixed(const CirInst *i) {
  return i->op == CIR_CALL && i->call ? i->call->nfixed : 0;
}
/* Shared exact symbol classification for C calls and hosted source ABI
 * metadata. Keep it independent of LLVM spelling/physical register slots. */
static inline unsigned cir_setjmp_symbol_arity(const char *s) {
  if (!s)return 0;
  if (!strcmp(s,"setjmp")||!strcmp(s,"_setjmp"))return 1;
  if (!strcmp(s,"sigsetjmp")||!strcmp(s,"__sigsetjmp"))return 2;
  return 0;
}
static inline bool cir_returns_twice(const CirInst *i) {
  return (i->call_flags&CIR_CALL_RETURNS_TWICE) != 0;
}
static inline bool cir_variadic(const CirInst *i) {
  return (i->call_flags&CIR_CALL_VARIADIC) != 0;
}
static inline bool cir_ms_abi(const CirInst *i) {
  return (i->call_flags&CIR_CALL_MS_ABI) != 0;
}
static inline bool cir_private_direct_call(const CirInst *i) {
  return (i->call_flags&CIR_CALL_PRIVATE_DIRECT) != 0;
}

typedef struct {
  CirInst *inst;
  size_t len, cap;
  uint32_t scope, scope_mixed;
} CirBlock;
/* Place the tail flags after the pointer-sized fields to avoid internal padding. */
typedef struct {
  const char *name;
  SrcLoc loc;
  CirType result;
  CirType *params;
  size_t nparams;
  CirBlock *blocks;
  size_t len, cap;
  const char *section;
  CirId next_id;
  unsigned alignment;
  uint16_t lto_sig;
  bool internal, variadic, weak, has_alloca, ms_abi, preserve_none, gnu_setjmp;
  bool retain, maybe_unused_private, private_unplaced, noipa, noinline,
      inline_hint, always_inline, has_musttail;
  uint32_t x64_vector_on, x64_vector_off; /* source-only per-function ISA delta */
  unsigned char x64_isa;
  bool x64_isa_valid; /* source-effective scalar ISA permissions (including explicit off). */
  /* Set only on this source definition. No type/ABI or CIR wire meaning. */
  bool source_restrict_byte_pair;
  uint8_t source_heat; /* FeHeat, native source only; not serialized */
  /* Per-parameter `restrict` qualifiers from the source prototype. Native
   * source lowering only: not part of the CIR type/ABI and not serialized. */
  uint8_t *param_restrict;
  /* Native-only provenance of fixed C objects created beneath a proven
   * callback expansion. IDs are ordinary CIR_LOCAL identities. The arena
   * owns this list; source metadata is neither serialized nor an alias proof. */
  CirId *inline_homes;
  size_t ninline_homes, inline_home_cap;
  bool inline_residency;
  bool has_escape_facts; /* true when CIR_LOCAL.subop carries AST escape classification */
  unsigned constant_dispatches, constant_tests; /* source-only call-site count */
  unsigned early_source_assumes; /* native source-only branch proofs */
  const uint32_t *llvm_shapes; /* source result, then logical params; opt-in side facts */
  /* Source-only lexical scope tree for CIR_LOCAL frame-slot coloring (not serialized).
   * Scope 0 is the function root scope; scope IDs 1..nscopes have parent scope_parent[s].
   * local_scope[id] records the enclosing lexical scope of a CIR_LOCAL value ID. */
  uint32_t *scope_parent;
  uint32_t nscopes, scope_cap;
  uint32_t *local_scope;
  uint32_t local_scope_cap;
} CirFn;

typedef struct {
  size_t offset;
  unsigned width;
  const char *symbol;
  int64_t addend;
  const char *subtract; /* optional second symbol for a same-section difference */
} CirReloc;

/* Pack all booleans into the single 8-byte tail word so CirData fits in 1 cacheline (64 B). */
typedef struct {
  const char *name;
  size_t size, align;
  const unsigned char *bytes; /* NULL = zero-initialized storage */
  const CirReloc *relocs;
  size_t nrelocs;
  const char *section;
  bool internal, readonly, tls, weak, retain;
  bool array_object; /* source array variable, not byte-backed struct or literal storage */
} CirData;

typedef struct {
  const char *name, *target; /* target NULL means an undefined weak declaration */
  bool internal, weak;
} CirLink;
typedef struct {
  const char *name;
  FeVisibility visibility;
  bool weak_undefined;
} CirVisibility;
/* LLVM-only source declaration metadata. Native CIR and its object wire
 * formats do not transport source prototypes. */
typedef struct {
  const char *name, *unsupported;
  CirType result;
  const CirType *params;
  size_t nparams;
  bool variadic, returns_twice; /* exact source attribute or checked hosted setjmp ABI */
  const uint32_t *llvm_shapes; /* result followed by params */
} CirLLVMPrototype;
/* Source-only ordinary function inlining policy for the opt-in AIR LLVM
 * module. Not part of C calling convention, and never serialized. */
enum { CIR_LLVM_INLINE_ALWAYS = 1, CIR_LLVM_INLINE_NEVER = 2 };
typedef struct {
  const char *name;
  unsigned policy;
} CirLLVMInlineAttr;
typedef struct {
  const uint32_t *shapes;
  size_t count;
} CirLLVMCallShape;
typedef enum { CIR_BYTES_UNKNOWN, CIR_BYTES_LITTLE,
  CIR_BYTES_BIG } CirByteOrder;
enum { CIR_MEMORY_FIXED_BUILTINS = 1u, CIR_MEMORY_NATIVE_BULK = 2u,
       CIR_MEMORY_NATIVE_RUNTIME = 4u };
typedef struct {
  CirFn **fns;
  size_t len, cap;
  CirData *data;
  size_t ndata, datacap;
  size_t *asan_global_tail; /* native ELF only: physical padding, never symbol extent */
  size_t asan_global_count;
  CirLink *links;
  size_t nlinks, linkcap;
  CirVisibility *visibility;
  size_t nvisibility, visibilitycap;
  /* Optional derived lookup table; source order and full-CIR wire format stay unchanged. */
  size_t *visibility_slots, visibility_slots_cap;
  Strs file_asm; /* source-authored GNU assembler blocks in lexical order */
  const char *llvm_source_name; /* original translation unit name, LLVM output only */
  Strs llvm_external_objects; /* named external non-TLS object declarations, LLVM output only */
  CirLLVMPrototype *llvm_prototypes; /* external function declarations sorted by ELF name */
  size_t llvm_nprototypes;
  CirLLVMCallShape *llvm_call_shapes;
  size_t llvm_ncall_shapes, llvm_call_shape_cap;
  CirLLVMInlineAttr *llvm_inline_attrs; /* sorted attributed source symbols only */
  size_t llvm_ninline_attrs;
  bool prune_orphan_statics;
  unsigned sanitizer, sanitizer_recover; /* source checks retain typed operands */
  bool sanitizer_wrapv, sanitizer_strict_flex, sanitizer_scope;
  size_t sanitizer_next_string;
  const char *sanitizer_last_path, *sanitizer_last_symbol;
  bool fp_contract, fp_contract_risc; /* native source AOT only */
  bool fp_contract_private_array; /* bounded native x64 scalar contraction */
  bool fp_contract_vector; /* source permits nontrapping contraction of indexed expressions */
  bool freestanding_memory; /* explicit out-of-line memory ABI; native ELF only */
  uint8_t memory_builtin_policy; /* CIR_MEMORY_*; compiler option, not serialized */
  bool optimize_switches, merge_switch_returns;
  bool inline_constant_dispatch; /* native source-only opt-in */
  bool inline_branchy; /* experimental direct branch-only leaves */
  uint32_t x64_vector_base; /* TU permission baseline for source inlining contracts */
  bool tail_once_blocks; /* preserve_none mandatory-handler source blocks */
  bool logical_value_chains; /* Materialize nested short-circuit C values only once. */
  bool bitfield_span_loads; /* Narrow regular pointer-based unsigned bit-field loads at native O3. */
  bool dead_entry_homes; /* Elide unread scalar homes using the existing private-use proof. */
  bool sroa_small_partitions; /* Fully covered ordinary private 12-byte record copies. */
  bool record_select_inline; /* O3 native small by-value record joins. */
  bool minmax_select; /* trial: reuse already evaluated ordinary operands in typed min/max */
  bool minmax_local_select; /* separate opt-in for already evaluated local scalar min/max */
  bool inline_small; /* bounded same-TU static C helpers */
  CirByteOrder constant_byte_order; /* zero disables constant object byte folding */
  bool scalar_tbaa; /* source-only, opt-in scalar alias provenance; never serialized */
  bool native_byte_loops; /* preserve exact source wrapper shape for native CIR rules */
  bool unroll_loops, peel_loops, trace_tails; /* enable bounded exact-trip C loop expansion */
  unsigned unroll_max_trip, unroll_budget; /* 0 = defaults (8 trips / 96 nodes) */
  bool kernel_image; /* non-PIC, statically bound kernel definitions */
  bool conserve_stack; /* use ABI-owned parameter homes rather than duplicate */
  bool lto; /* carry source ABI signatures for the private cross-TU pass */
  struct CirLiteralIndex *literal_index; /* transient construction scratch; never serialized */
  bool tail_cond_returns; /* native source-only: expose terminal calls to the ABI gate */
  bool inline_proven_callbacks; /* native source-only opt-in, not serialized */
  bool inline_residency; /* native callback home policies */
  bool direct_scalar_params; /* d.txt P1: bind read-only scalar params directly */
  bool mem_origin_census; /* d.txt P0: print declaration-level origin census */
  bool direct_scalar_locals; /* experimental shared entry-prefix read-only locals */
  bool pair_leaves; /* Native SysV two-INTEGER leaf lowering. */
  bool sroa_record_snapshot; /* source-only request for record qualifier facts */
  bool sroa_word_copy_out; /* source-only plain record facts for bounded word copies */
} CirModule;

typedef enum {
  CIR_TARGET_X86_64 = 0, CIR_TARGET_AARCH64 = 1, CIR_TARGET_RV64 = 2,
  CIR_TARGET_AIRBC = 3, CIR_TARGET_WASM32 = 4, CIR_TARGET_WASM64 = 5,
  CIR_TARGET_S390X = 6, CIR_TARGET_E2K = 7
} CirTarget;
typedef enum { CIR_PIC, CIR_ABSOLUTE_SMALL, CIR_ABSOLUTE_KERNEL } CirCodeModel;
typedef enum {
  CIR_SCHEDULE_FAST, CIR_SCHEDULE_FULL, CIR_SCHEDULE_EGRAPH
} CirSchedule;
enum {
  CIR_HOME_BLOCK_OFF, CIR_HOME_BLOCK_ALL, CIR_HOME_BLOCK_DISPATCH
};
typedef struct {
  CirTarget target;
  CirSchedule schedule;
  bool frame_slp; /* Native C23 leaf private-frame SLP policy. */
  bool fp_no_traps, fma_frame_slp; /* opt-in, not blanket fast-math */
  bool frame_pointer, no_sse, no_x87, verbose_asm, kernel_stack8,
      skip_rax_setup;
  bool async_unwind, sibling_calls, forward_local_stores, prefer_c_fallthrough;
  bool function_sections, data_sections, source_heat_hints;
  bool shared_ssa, leaf_ssa, shared_licm, scalar_mem2reg, scoped_mem2reg;
  bool private_scalar_snapshot; /* Exact ordinary byte copies into a scalar home. */
  bool sroa_ssa_copy_out; /* Share the scalar-version planner for opt-in O3 copy-out. */
  bool cross_licm_o3; /* Native C O3 only, within the existing scalar cross-SSA gate. */
  /* Same-block private definitions: explicit all, automatic dispatch, or off. */
  uint8_t block_provenance;
  uint8_t x64_select; /* Native C AOT selector mask. */
  uint8_t large_dispatch_slots; /* 0 disabled, 1 O3 auto, 2 explicit full scoped planner. */
  bool dispatch_homes; /* Opt-in persistent homes for switch dispatch. */
  uint8_t var_home_reuse; /* 0 disabled, 1 explicit, 2 automatic for mixed register classes. */
  bool graph_labels; /* Admit verified block-leading label dispatch to graph allocation. */
  bool cross_snapshots, cross_direct_exports; /* Explicit native AOT experiments. */
  bool call_affinity; /* Experimental outgoing SysV GPR hints; off by default. */
  bool inner_mem2reg; /* Private initialized scalar homes defined after entry. */
  bool graph_regalloc; /* Selected native x64 allocation policy (default at -O3 only). */
  bool global_regalloc; /* Whole-function linear scan in the x64 allocator. */
  bool loop_idioms; /* Opt-in AIR counted-loop recognition (cfg_loop_idiom.h). */
  bool loop_vectorize; /* Opt-in AIR counted-loop vectorization (block_vectorize_counted.h). */
  bool vplan_paired_reduce; /* optional complete-pair integer reductions */
  bool vplan_early_canonicalize; /* target-independent, source-owned AIR before planning */
  bool vector_ssa; /* legacy unmarked producer request */
  uint32_t target_features; /* Full AIR_FEATURE_* mask from -march. */
  bool use_avx; /* -march selected an AVX-capable target. */
  bool march_explicit; /* -march was given (generic included). */
  bool wasm_object; /* emit a relocatable Wasm object instead of a module */
  bool air_unroll; /* bounded known-trip loop unroll before AIR codegen */
  bool slp; /* select guarded SLP when the AIRcc SLP pass is linked */
  bool heavy; /* AOT heavy mode: aggressive unroll caps and Tier-3 bucket */
  bool aggressive_aot; /* explicit -O3-aggressive / --air-tier3, not ordinary -O3 */
  bool no_retain_values, no_retain_exports; /* legacy unmarked client vetoes */
  const struct AirSlpCertificate *slp_certificate; /* typed-CIR provenance; NULL = no-op */
  bool air_multi_address;
  bool vector_aa; /* independent native x64 vector frame-range experiment */
  bool air_remat, air_cfg_thread, air_cmov, air_local_slots,
      air_shared_epilogue, air_icache_layout, air_fn_layout,
      air_strict_aliasing, air_skip_verify, indirect_mem2reg, indirect_ssa,
      label_sched, label_combine, indirect_sccp, indirect_gvn, opt_stats;
  bool x64_icache_elf_entry; /* already opted-in native SysV C ELF layout only */
  int8_t cuda_coproc; /* 0 default disabled in aircc, 1 --air-cuda-coproc, -1 --no-air-cuda-coproc */
  bool x64_icache_layout_default; /* normal native SysV C O3, conservative per-function eligibility */
  bool x64_icache_layout_explicit_off; /* explicit veto, including automatic PGO layout */
  bool x64_icache_selective16; /* independent native ELF placement pilot */
  bool x64_icache_switch; /* native ELF explicit-switch placement */
  bool x64_icache_switch_explicit_off; /* user passed --no-air-icache-switch */
  bool x64_icache_cold16; /* allow proved cold single-entry preheaders */
  const char *pgo_gen_path; /* non-NULL: emit PGO block counters + descriptors */
  const char *pgo_use_path; /* non-NULL: load AIPGO001 profile & attach hints */
  uint64_t pgo_build_id; /* build identity shared across gen and use runs */
  bool lowbits_operands, lowbits_guard_loops;
  bool rotate_idioms; /* native x64 constant-count rotate selector */
  bool air_cfg_cleanup; /* remove blocks unreachable after CFG/slot folding */

  bool dom_gvn, simple_pre; /* independent opt-in AOT experiments */
  bool features_valid;
  bool compact_wide_div; /* Local normalized 65..128-bit divmod in native x64 C AOT. */
  bool x64_void_return; /* Request only. The result certificate is per definition. */
  AirFeatures features; /* resolved per TU; producer capabilities, not ISA */
  AirX64IcacheTuning x64_icache_tuning;
  const char *debug_input; /* NULL suppresses DWARF source metadata */
  CirCodeModel code_model;
  uint8_t tls_exec_mode; /* 0 = TLSGD, 1 = executable IE/LE, 2 = force LE */
  unsigned fn_align_log2; /* 0 is default 16, otherwise log2(alignment)+1 */
  unsigned fn_layout_align_log2; /* 0 is default 64, otherwise log2(alignment)+1 */
  double fn_layout_cold_percent;
  bool fn_layout_cold_set; /* zero-initialized clients keep the default 1% */
  unsigned warn_frame_gt; /* warn about explicit local area at a lower bound */
  bool direct_risc_frame_offsets; /* legacy unmarked producer request */
  bool tail_word_forward; /* bounded native scalar tail handlers, private word to unsigned bytes */
  bool tail_framed_locals; /* checked private PN homes with the actual RBP reservation retained */
  bool tail_handler_homes; /* native checked scalar handler with real debug lines */
  bool large_dispatch_leaves; /* native source-only: private aggregate leaf budget */
  bool wrapv; /* -fwrapv / -fno-strict-overflow: suppress AIR_FLAG_NSW on signed ops */
} CirOptions;

CirType cir_type(const Type *t);
CirFn *cir_function(CirModule *m, const char *name, CirType result,
                    const CirType *params, size_t nparams, bool internal, bool variadic);
CirId cir_block(CirFn *fn);
enum {
  CIR_LLVM_SHAPE_NONE, CIR_LLVM_SHAPE_PAIR, CIR_LLVM_SHAPE_I64_I32,
  CIR_LLVM_SHAPE_PTR_I32
};
uint32_t cir_llvm_shape(const Type *t);
uint32_t cir_llvm_call_shapes(CirModule *m,const uint32_t *shapes,size_t n);
CirCall *cir_call_alloc(size_t nargs, size_t nfixed, bool with_types);
/* Calls with already-evaluated arguments share the allocation and initialization
 * contract. Zero arguments retain the canonical NULL representation. */
static inline CirCall *cir_call_typed_args(const CirId *args,const CirType *types,size_t n) {
  CirCall *c = cir_call_alloc(n,0,true);
  if (c)for (size_t k=0;k<n;k++) {
    c->args[k] = args[k];
    c->arg_types[k] = types[k];
  }
  return c;
}
static inline CirCall *cir_call_uniform_args(const CirId *args,CirType type,size_t n) {
  CirCall *c = cir_call_alloc(n,0,true);
  if (c)for (size_t k=0;k<n;k++) {
    c->args[k] = args[k];
    c->arg_types[k] = type;
  }
  return c;
}

/* Clone the arguments and common source heat, remapping value IDs.
   Callers select any other transient or module-specific metadata. */
CirCall *cir_call_remap_args(const CirCall *call, const CirId *ids);
/* LTO word signature from lowered types (0 when a type has no exact code). */
unsigned cir_lto_word_signature(CirType ret, const CirType *args, size_t nargs);
CirId cir_push(CirFn *fn, CirId block, CirInst inst);
CirId cir_push_entry_local(CirFn *fn, CirInst inst);
uint32_t cir_push_scope(CirFn *f, uint32_t parent);
uint32_t cir_scope_lca(const CirFn *f, uint32_t a, uint32_t b);
void cir_set_local_scope(CirFn *f, CirId id, uint32_t scope);
void cir_add_data(CirModule *m, CirData data);
void cir_instrument_sanitizers(CirModule *m,unsigned enabled,bool wrapv,const char *input);
void cir_ubsan_check(CirModule *m,CirFn *f,CirId b,unsigned op,unsigned width,unsigned flags,CirId a,CirId z,SrcLoc l);
void cir_asan_scope_marker(CirFn *f,CirId b,CirId object,uint64_t size,bool end,SrcLoc l);
void cir_ubsan_float_check(CirModule *m,CirFn *f,CirId b,CirId a,unsigned source_bits,unsigned dest_bits,bool uns,SrcLoc l);
void cir_add_link(CirModule *m, CirLink link);
void cir_add_visibility(CirModule *m, CirVisibility visibility, SrcLoc loc);
const CirVisibility *cir_symbol_visibility(const CirModule *m, const char *name);
void cir_verify(const CirModule *m);
void cir_verify_function(const CirFn *f);
void cir_optimize_terminal_returns(CirModule *m);
unsigned cir_optimize_self_tail_loops(CirModule *m,bool bound);
void cir_optimize_unreachable_branches(CirModule *m);
void cir_optimize_source_unreachable_branches(CirModule *m);
void cir_dump(FILE *out, const CirModule *m);
/* Distinct production passes. */
void fe_lower_cir(CirModule *m, Var *globals, FeVisibility default_visibility);
unsigned cir_lto_signature(const Type *ft);
int cir_lto_export(FILE *out,const CirModule *m);
int cir_thin_export(FILE *out,const CirModule *m);
void cir_lto_import(CirModule *m,const char *own,const Strs *peers);
bool cir_lower_x87(CirModule *m, bool *touched); /* true if any CIR was rewritten; touched[k] marks rewritten functions */
struct AirIasStream;
void cir_emit_data_stream(FILE *out, const CirModule *m, CirCodeModel model, bool data_sections,
                          unsigned min_align,struct AirIasStream *stream);
void cir_emit_data(FILE *out, const CirModule *m, CirCodeModel model, bool data_sections,
                   unsigned min_align);
void cir_emit_links(FILE *out, const CirModule *m);
void cir_emit_symbol_visibility(FILE *out, const CirModule *m, const char *name);
bool cir_retains_section(const CirModule *m,const char *section);
/* The direct emitter checks a caller-supplied CIR module before using it. */
void cir_emit_air(FILE *out, const CirModule *m, const CirOptions *options);
/* Frontend pipeline: verify raw CIR, legalize, then open and emit output. */
FILE *cir_compile_air(CirModule *m, const CirOptions *options, const char *path);
/* Single-process AIR + integrated assembler pipeline: emit x86-64 ELF object. */
FILE *cir_compile_airbc(const CirModule *m, const char *entry, const char *path);
FILE *cir_compile_air_object(CirModule *m, const CirOptions *options,
                             const char *input_name, const char *path);
/* Wasm64 module pipeline: emit one binary .wasm module for the translation
 * unit (freestanding subset; no libc imports). */
FILE *cir_compile_wasm_module(CirModule *m, const CirOptions *options,
                             const char *path);

static inline bool cir_frame_address_escapes(const CirFn *c) {
  if (!c || !c->len || c->next_id <= 1) return false;
  bool has_fa = false;
  for (size_t b = 0; b < c->len; b++) {
    const CirBlock *bb = &c->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_FRAME_ADDRESS) {
        if (i->imm != 0) return true;
        has_fa = true;
      }
    }
  }
  if (!has_fa) return false;
  if (c->next_id > 524288u) return true;
  uint8_t *taint = calloc(c->next_id, 1);
  uint8_t *priv_loc = calloc(c->next_id, 1);
  uint8_t *loc_taint = calloc(c->next_id, 1);
  if (!taint || !priv_loc || !loc_taint) {
    free(taint);
    free(priv_loc);
    free(loc_taint);
    return true;
  }
  for (size_t b = 0; b < c->len; b++) {
    const CirBlock *bb = &c->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_FRAME_ADDRESS && i->id && i->id < c->next_id)
      taint[i->id] = 1;
      else if (i->op == CIR_LOCAL && i->id && i->id < c->next_id &&
               !(i->subop & CIR_LOCAL_ADDR_TAKEN) && i->imm > 0 && i->imm <= 8)
      priv_loc[i->id] = 1;
    }
  }
  for (size_t b = 0; b < c->len; b++) {
    const CirBlock *bb = &c->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_LOCAL) continue;
      bool direct_mem = (i->op == CIR_LOAD || i->op == CIR_STORE) &&
      !(i->type.flags &(CIR_VOLATILE | CIR_ATOMIC));
      if (i->a && i->a < c->next_id && priv_loc[i->a] && !direct_mem) priv_loc[i->a] =
          0;
      if (i->b && i->b < c->next_id && priv_loc[i->b]) priv_loc[i->b] = 0;
      if (i->op == CIR_SELECT && i->yes && i->yes < c->next_id && priv_loc[i->yes])
      priv_loc[i->yes] = 0;
      for (size_t n = 0; n < cir_nargs(i); n++) {
        CirId a = cir_arg(i, n);
        if (a && a < c->next_id && priv_loc[a]) priv_loc[a] = 0;
      }
      const CirAsm *ca = cir_assembly(i);
      if (ca) {
        for (size_t n = 0; n < ca->nops; n++) {
          if (ca->ops[n].address && ca->ops[n].address < c->next_id) priv_loc[ca->ops[n].address] =
              0;
          if (ca->ops[n].value && ca->ops[n].value < c->next_id) priv_loc[ca->ops[n].value] =
              0;
        }
      }
    }
  }
  bool escaped = false, changed = true;
  for (unsigned pass = 0; pass < 8 && changed && !escaped; pass++) {
    changed = false;
    for (size_t b = 0; b < c->len && !escaped; b++) {
      const CirBlock *bb = &c->blocks[b];
      for (size_t k = 0; k < bb->len && !escaped; k++) {
        const CirInst *i = &bb->inst[k];
        bool a_t = i->a && i->a < c->next_id && taint[i->a];
        bool b_t = i->b && i->b < c->next_id && taint[i->b];
        bool y_t = i->op == CIR_SELECT && i->yes && i->yes < c->next_id
            && taint[i->yes];
        for (size_t n = 0; n < cir_nargs(i); n++) {
          CirId a = cir_arg(i, n);
          if (a && a < c->next_id && taint[a]) {
            escaped = true;
            break;
          }
        }
        if (escaped) break;
        const CirAsm *ca = cir_assembly(i);
        if (ca) {
          for (size_t n = 0; n < ca->nops; n++) {
            if ((ca->ops[n].address && ca->ops[n].address < c->next_id && taint[ca->ops[n].address]) ||
                (ca->ops[n].value && ca->ops[n].value < c->next_id && taint[ca->ops[n].value])) {
              escaped = true;
              break;
            }
          }
          if (escaped) break;
        }
        switch (i->op) {
          case CIR_FRAME_ADDRESS :
          break;
          case CIR_CAST : case CIR_ADD : case CIR_SUB : case CIR_AND : case CIR_OR :
          case CIR_XOR : case CIR_SHL : case CIR_SHR : case CIR_NEG : case CIR_BNOT :
          case CIR_SELECT :
          if ((a_t || b_t || y_t) && i->id && i->id < c->next_id && !taint[i->id]) {
            taint[i->id] = 1;
            changed = true;
          }
          break;
          case CIR_EQ : case CIR_NE : case CIR_LT : case CIR_LE : case CIR_GT : case CIR_GE :
          case CIR_BRANCH :
          break;
          case CIR_STORE :
          if (a_t) {
            escaped = true;
            break;
          }
          if (b_t) {
            if (i->a && i->a < c->next_id && priv_loc[i->a] &&
                !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC))) {
              if (!loc_taint[i->a]) {
                loc_taint[i->a] = 1;
                changed = true;
              }
            } else {
              escaped = true;
            }
          }
          break;
          case CIR_LOAD :
          if (a_t) {
            escaped = true;
            break;
          }
          if (i->a && i->a < c->next_id && loc_taint[i->a] &&
              i->id && i->id < c->next_id && !taint[i->id]) {
            taint[i->id] = 1;
            changed = true;
          }
          break;
          default :
          if (a_t || b_t) escaped = true;
          break;
        }
      }
    }
  }
  free(taint);
  free(priv_loc);
  free(loc_taint);
  return escaped || changed;
}

#endif
