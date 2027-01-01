/* Shared typed, effect-aware Apter CIR for AIR frontends (C23 & HolyC).
 *
 * Data layout:
 *   Extends Aiwnios's Apter-tree chunked arena (c/cir.h): immovable 256-node
 *   slabs (AIR_CIR_CHUNK_SZ = 256), stable 1-based node IDs, O(1) single-slab
 *   fast path, tombstone removal, dense execution-order index (order[]), and
 *   parallel side tables for variable-arity operands, storage homes, blocks,
 *   calls, switches, inline asm, and explicit data-hazard edges.
 *
 * Contract:
 *   - Explicit value type AND storage type per node, plus first-class typed
 *     storage homes for alias and ABI disambiguation.
 *   - Unified opcode set covering the AIRcc C23 CIR opcode vocabulary plus
 *     HolyC operations.
 *   - Per-operation register/flags, memory/ordering, and control effects.
 *   - Explicit RAW/WAR/WAW hazard graph + Apter-64 bitmask view respecting
 *     private-home disjointness, volatile serialization, C11/C23/HolyC atomic
 *     orderings, register/flag clobbers, stack marks, and trap/call barriers.
 *
 * This is the in-memory shared CIR representation; serialized LTO wire formats
 * (e.g. .air.full.cir v1/v2/v3) remain versioned separately. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "air/ir.h"
#include "air/scalar_storage.h"
#include "air/shift_rotate.h"

/* ---- Apter chunked slab geometry (shared with c/cir.h) ---- */
#define AIR_CIR_NONE       0
#define AIR_CIR_HEAD       0
#define AIR_CIR_CHUNK_BITS 8u
#define AIR_CIR_CHUNK_SZ   (1u << AIR_CIR_CHUNK_BITS) /* 256 nodes/slab */
#define AIR_CIR_CHUNK_MASK (AIR_CIR_CHUNK_SZ - 1u)

/* ---- Producer dialect provenance ---- */
typedef enum {
  AIR_CIR_DIALECT_SHARED = 0,
  AIR_CIR_DIALECT_C23    = 1,
  AIR_CIR_DIALECT_HOLYC  = 2,
} AirCirDialect;

/* Register-file/ABI family of the producer. Selects the call-clobber masks;
 * the register numbers are the architecture's own encoding (x86 GPR order,
 * AArch64 x0..x30, RV64 x0..x31). Defaults to x86-64 SysV on init. */
typedef enum {
  AIR_CIR_TARGET_X86_64  = 0,
  AIR_CIR_TARGET_AARCH64 = 1,
  AIR_CIR_TARGET_RV64    = 2,
  AIR_CIR_TARGET_S390X   = 3,
  AIR_CIR_TARGET_E2K     = 4,
} AirCirTarget;

/* ---- Explicit value & storage types ---- */
typedef enum {
  AIR_CIR_TY_VOID  = 0,
  AIR_CIR_TY_INT   = 1,
  AIR_CIR_TY_FLOAT = 2,
  AIR_CIR_TY_PTR   = 3,
  AIR_CIR_TY_BOOL  = 4,
  AIR_CIR_TY_VEC   = 5,
  AIR_CIR_TY_AGG   = 6,
} AirCirTypeKind;

enum {
  AIR_CIR_TF_NONE      = 0u,
  AIR_CIR_TF_UNSIGNED  = 1u << 0,
  AIR_CIR_TF_VOLATILE  = 1u << 1,
  AIR_CIR_TF_ATOMIC    = 1u << 2,
  AIR_CIR_TF_BOOL      = 1u << 3,
  AIR_CIR_TF_BY_MEMORY = 1u << 4,
  AIR_CIR_TF_SEG_FS    = 1u << 5,
  AIR_CIR_TF_SEG_GS    = 1u << 6,
  AIR_CIR_TF_SEG_MASK  = AIR_CIR_TF_SEG_FS | AIR_CIR_TF_SEG_GS,
  AIR_CIR_TF_RESTRICT  = 1u << 7,
};

typedef enum {
  AIR_CIR_AS_FLAT   = 0,
  AIR_CIR_AS_FRAME  = 1,
  AIR_CIR_AS_GLOBAL = 2,
  AIR_CIR_AS_FS     = 3,
  AIR_CIR_AS_GS     = 4,
} AirCirAddrSpace;

/* Compact 16-byte type descriptor for both SSA values and memory storage. */
typedef struct {
  uint8_t kind;       /* AirCirTypeKind */
  uint8_t flags;      /* AIR_CIR_TF_* */
  uint8_t abi;        /* AIR_ABI_* packed SysV eightbytes or whole-object marker */
  uint8_t addr_space; /* AirCirAddrSpace */
  uint32_t bits;      /* semantic bit width (1, 8, 16, 32, 64, 80, 128, _BitInt) */
  uint32_t size;      /* storage byte width */
  uint32_t align;     /* storage byte alignment (power of 2, or 0 if unspecified) */
} AirCirType;

_Static_assert(sizeof(AirCirType) == 16, "AirCirType must remain 16 bytes");

/* ---- Explicit typed storage homes ---- */
typedef enum {
  AIR_CIR_HOME_UNKNOWN     = 0,
  AIR_CIR_HOME_LOCAL_FRAME = 1,
  AIR_CIR_HOME_PARAM       = 2,
  AIR_CIR_HOME_VIRTUAL_VAR = 3,
  AIR_CIR_HOME_GLOBAL      = 4,
  AIR_CIR_HOME_STATIC      = 5,
  AIR_CIR_HOME_TLS         = 6,
  AIR_CIR_HOME_BLOCK_VALUE = 7, /* nonescaping scalar, stores define local SSA values */
} AirCirStorageKind;

typedef struct {
  uint32_t id;             /* 1-based stable home ID */
  uint8_t kind;            /* AirCirStorageKind */
  uint8_t is_private;      /* proven non-escaping / address-not-taken */
  uint8_t is_readonly;     /* immutable storage */
  uint8_t is_volatile;     /* volatile object storage */
  uint8_t is_atomic;       /* atomic object storage */
  uint8_t pad[3];
  AirCirType storage_type; /* declared storage width, signedness, alignment */
  int64_t frame_offset;    /* logical frame offset when fixed (0 if unassigned) */
  uint32_t source_id;      /* producer-local declaration / CIR node ID */
  const char *name;        /* optional borrowed symbol / local name */
} AirCirStorageHome;

/* ---- Unified opcode set (all AIRcc C23 opcodes + HolyC extensions) ---- */
typedef enum {
  AIR_CIR_OP_NOP = 0, /* sentinel / tombstone */

  /* Values, parameters, constants, storage & symbol addresses */
  AIR_CIR_OP_PARAM,
  AIR_CIR_OP_CONST,
  AIR_CIR_OP_FCONST,
  AIR_CIR_OP_LOCAL,
  AIR_CIR_OP_SYMBOL,
  AIR_CIR_OP_TLS_ADDR,
  AIR_CIR_OP_LABEL_MARK,
  AIR_CIR_OP_LABEL_ADDR,
  AIR_CIR_OP_FRAME_ADDRESS,
  AIR_CIR_OP_RETURN_ADDRESS,

  /* Virtual slots & pinned physical registers */
  AIR_CIR_OP_VGET,
  AIR_CIR_OP_VSET,
  AIR_CIR_OP_REG_GET,
  AIR_CIR_OP_REG_SET,

  /* Memory, aggregate copy, dynamic stack */
  AIR_CIR_OP_LOAD,
  AIR_CIR_OP_STORE,
  AIR_CIR_OP_COPY,
  AIR_CIR_OP_ALLOCA,
  AIR_CIR_OP_VLA_ALLOC,
  AIR_CIR_OP_STACK_SAVE,
  AIR_CIR_OP_STACK_RESTORE,

  /* Conversions & selection */
  AIR_CIR_OP_CAST,
  AIR_CIR_OP_TO_BOOL,
  AIR_CIR_OP_SELECT,

  /* Scalar arithmetic & bitwise */
  AIR_CIR_OP_ADD,
  AIR_CIR_OP_SUB,
  AIR_CIR_OP_MUL,
  AIR_CIR_OP_DIV,
  AIR_CIR_OP_MOD,
  AIR_CIR_OP_SHL,
  AIR_CIR_OP_SHR, /* signedness in value_type chooses SAR vs logical SHR */
  AIR_CIR_OP_AND,
  AIR_CIR_OP_OR,
  AIR_CIR_OP_XOR,
  AIR_CIR_OP_NEG,
  AIR_CIR_OP_BNOT,
  AIR_CIR_OP_LNOT,
  AIR_CIR_OP_PTRADD,

  /* Scalar comparisons */
  AIR_CIR_OP_EQ,
  AIR_CIR_OP_NE,
  AIR_CIR_OP_LT,
  AIR_CIR_OP_LE,
  AIR_CIR_OP_GT,
  AIR_CIR_OP_GE,

  /* Control flow */
  AIR_CIR_OP_CALL,
  AIR_CIR_OP_JUMP,
  AIR_CIR_OP_BRANCH,
  AIR_CIR_OP_RETURN,
  AIR_CIR_OP_UNREACHABLE,
  AIR_CIR_OP_INDIRECT_JUMP,
  AIR_CIR_OP_SWITCH,
  AIR_CIR_OP_GNU_SETJMP,
  AIR_CIR_OP_GNU_LONGJMP,

  /* Inline assembly & CPU hints */
  AIR_CIR_OP_ASM,
  AIR_CIR_OP_RAW_BYTES,
  AIR_CIR_OP_X64_PAUSE,

  /* Intrinsics, overflow, atomics, varargs */
  AIR_CIR_OP_BIT_INTRINSIC,
  AIR_CIR_OP_OVERFLOW,
  AIR_CIR_OP_ATOMIC_OP,
  AIR_CIR_OP_VA_START,
  AIR_CIR_OP_VA_COPY,
  AIR_CIR_OP_VA_END,
  AIR_CIR_OP_VA_ARG,

  /* Vector / SIMD & x86 ISA intrinsics */
  AIR_CIR_OP_VECTOR_CMP,
  AIR_CIR_OP_VECTOR_MOVEMASK,
  AIR_CIR_OP_VECTOR_SHR_BYTES,
  AIR_CIR_OP_VECTOR_BITWISE,
  AIR_CIR_OP_VECTOR_MOVNTDQ,
  AIR_CIR_OP_X64_CRC32,
  AIR_CIR_OP_X64_BMI,

  /* HolyC scalar math, bit-test, segment-base, subswitch & checks */
  AIR_CIR_OP_MIN,
  AIR_CIR_OP_MAX,
  AIR_CIR_OP_ABS,
  AIR_CIR_OP_SQRT,
  AIR_CIR_OP_SQR,
  AIR_CIR_OP_POW,
  AIR_CIR_OP_BIT_TEST,
  AIR_CIR_OP_BIT_TEST_SET,
  AIR_CIR_OP_BIT_TEST_RESET,
  AIR_CIR_OP_BIT_TEST_COMPLEMENT,
  AIR_CIR_OP_SEG_BASE,
  AIR_CIR_OP_F32_PACK_BITS,
  AIR_CIR_OP_F32_UNPACK_BITS,
  AIR_CIR_OP_SUB_CALL,
  AIR_CIR_OP_SUB_PROLOG,
  AIR_CIR_OP_SUB_RET,
  AIR_CIR_OP_BOUNDS_CHECK,

  AIR_CIR_OP_PREFETCH, /* non-faulting address hint, imm holds rw/locality */
  AIR_CIR_OP_VECTOR_LANE,
  AIR_CIR_OP_VECTOR_SPLAT,
  AIR_CIR_OP_VECTOR_MEM,
  AIR_CIR_OP_VECTOR_BLENDV,
  AIR_CIR_OP_COUNT
} AirCirOp;

/* Sub-opcodes for AIR_CIR_OP_ATOMIC_OP (mirrors C23 CirAtomic + explicit STORE). */
typedef enum {
  AIR_CIR_ATOMIC_LOAD          = 0,
  AIR_CIR_ATOMIC_STORE         = 1,
  AIR_CIR_ATOMIC_EXCHANGE      = 2,
  AIR_CIR_ATOMIC_COMPARE       = 3,
  AIR_CIR_ATOMIC_ADD           = 4,
  AIR_CIR_ATOMIC_SUB           = 5,
  AIR_CIR_ATOMIC_AND           = 6,
  AIR_CIR_ATOMIC_OR            = 7,
  AIR_CIR_ATOMIC_XOR           = 8,
  AIR_CIR_ATOMIC_THREAD_FENCE  = 9,
  AIR_CIR_ATOMIC_SIGNAL_FENCE  = 10,
} AirCirAtomicOp;

/* ---- Per-operation register, memory, and control effects ---- */
enum {
  AIR_CIR_MEM_NONE   = 0u,
  AIR_CIR_MEM_READ   = 1u << 0,
  AIR_CIR_MEM_WRITE  = 1u << 1,
  AIR_CIR_MEM_RMW    = AIR_CIR_MEM_READ | AIR_CIR_MEM_WRITE,
  AIR_CIR_MEM_ALLOC  = 1u << 2,
  AIR_CIR_MEM_STACK  = 1u << 3,
  AIR_CIR_MEM_OPAQUE = 1u << 4,
};

typedef enum {
  AIR_CIR_ORD_NONE         = 0, /* ordinary non-volatile, non-atomic */
  AIR_CIR_ORD_VOLATILE     = 1, /* compiler ordering barrier, exact access count */
  AIR_CIR_ORD_RELAXED      = 2, /* atomic, no cross-location ordering fence */
  AIR_CIR_ORD_CONSUME      = 3, /* data-dependent acquire */
  AIR_CIR_ORD_ACQUIRE      = 4, /* prevents later mem ops hoisting above */
  AIR_CIR_ORD_RELEASE      = 5, /* prevents earlier mem ops sinking below */
  AIR_CIR_ORD_ACQ_REL      = 6, /* both acquire and release */
  AIR_CIR_ORD_SEQ_CST      = 7, /* total sequential consistency / HolyC lock */
  AIR_CIR_ORD_SIGNAL_FENCE = 8, /* compiler-only thread-local fence */
} AirCirMemOrder;

enum {
  AIR_CIR_CTRL_NONE          = 0u,
  AIR_CIR_CTRL_MAY_TRAP      = 1u << 0,
  AIR_CIR_CTRL_BRANCH        = 1u << 1,
  AIR_CIR_CTRL_JUMP          = 1u << 2,
  AIR_CIR_CTRL_INDIRECT_JUMP = 1u << 3,
  AIR_CIR_CTRL_SWITCH        = 1u << 4,
  AIR_CIR_CTRL_CALL          = 1u << 5,
  AIR_CIR_CTRL_RETURN        = 1u << 6,
  AIR_CIR_CTRL_RETURNS_TWICE = 1u << 7,
  AIR_CIR_CTRL_NORETURN      = 1u << 8,
  AIR_CIR_CTRL_OPAQUE        = 1u << 9,
};

/* Status flags mask (aligned with Assemblair status flags). */
enum {
  AIR_CIR_FLAG_CF     = 1u << 0,
  AIR_CIR_FLAG_PF     = 1u << 1,
  AIR_CIR_FLAG_AF     = 1u << 2,
  AIR_CIR_FLAG_ZF     = 1u << 3,
  AIR_CIR_FLAG_SF     = 1u << 4,
  AIR_CIR_FLAG_OF     = 1u << 5,
  AIR_CIR_FLAGS_ALL   = (1u << 6) - 1u,
};

/* Special architectural register effects. */
enum {
  AIR_CIR_REG_NONE      = 0u,
  AIR_CIR_REG_SP_READ   = 1u << 0,
  AIR_CIR_REG_SP_WRITE  = 1u << 1,
  AIR_CIR_REG_FP_READ   = 1u << 2,
  AIR_CIR_REG_FS_READ   = 1u << 3,
  AIR_CIR_REG_FS_WRITE  = 1u << 4,
  AIR_CIR_REG_GS_READ   = 1u << 5,
  AIR_CIR_REG_GS_WRITE  = 1u << 6,
  AIR_CIR_REG_OPAQUE    = 1u << 7,
};

/* Standard x86-64 ABI caller-clobbered GPR masks (bit i == GPR i in x86 order). */
#define AIR_CIR_X64_SYSV_CALL_CLOBBER  UINT64_C(0x00000FC7) /* rax,rcx,rdx,rsi,rdi,r8..r11 */
#define AIR_CIR_X64_MS_CALL_CLOBBER    UINT64_C(0x00000F07) /* rax,rcx,rdx,r8..r11 */
#define AIR_CIR_X64_TEMPLE_CALL_CLOBBER UINT64_C(0x0000030F) /* rax,rcx,rdx,rbx,r8,r9 */
#define AIR_CIR_REG_MASK_ALL           UINT64_MAX

typedef struct {
  uint64_t gpr_read;
  uint64_t gpr_write;
  uint64_t gpr_clobber;
  uint32_t fpr_read;
  uint32_t fpr_write;
  uint32_t fpr_clobber;
  uint8_t flags_read;
  uint8_t flags_write;
  uint8_t special; /* AIR_CIR_REG_* */
  uint8_t pad;
} AirCirRegEffect;

/* ---- Data-hazard metadata ---- */
enum {
  AIR_CIR_HAZ_NONE          = 0u,
  AIR_CIR_HAZ_VOLATILE      = 1u << 0,
  AIR_CIR_HAZ_ATOMIC        = 1u << 1,
  AIR_CIR_HAZ_MEM_BARRIER   = 1u << 2,
  AIR_CIR_HAZ_CTRL_BARRIER  = 1u << 3,
  AIR_CIR_HAZ_REG_BARRIER   = 1u << 4,
  AIR_CIR_HAZ_STACK_BARRIER = 1u << 5,
  AIR_CIR_HAZ_ALIAS_UNKNOWN = 1u << 6,
  /* Summary bits populated by air_cir_analyze_hazards(). */
  AIR_CIR_HAZ_HAS_RAW       = 1u << 7,
  AIR_CIR_HAZ_HAS_WAR       = 1u << 8,
  AIR_CIR_HAZ_HAS_WAW       = 1u << 9,
};

typedef struct {
  AirCirRegEffect reg;
  uint8_t mem;           /* AIR_CIR_MEM_* */
  uint8_t mem_order;     /* AirCirMemOrder */
  uint16_t ctrl;         /* AIR_CIR_CTRL_* */
  uint16_t hazard_flags; /* AIR_CIR_HAZ_* */
  uint16_t pad;
} AirCirEffects;

enum {
  AIR_CIR_DEP_NONE     = 0u,
  AIR_CIR_DEP_SSA_RAW  = 1u << 0,
  AIR_CIR_DEP_MEM_RAW  = 1u << 1,
  AIR_CIR_DEP_MEM_WAR  = 1u << 2,
  AIR_CIR_DEP_MEM_WAW  = 1u << 3,
  AIR_CIR_DEP_REG_RAW  = 1u << 4,
  AIR_CIR_DEP_REG_WAR  = 1u << 5,
  AIR_CIR_DEP_REG_WAW  = 1u << 6,
  AIR_CIR_DEP_VOLATILE = 1u << 7,
  AIR_CIR_DEP_ATOMIC   = 1u << 8,
  AIR_CIR_DEP_BARRIER  = 1u << 9,
  AIR_CIR_DEP_CTRL     = 1u << 10,
};

typedef enum {
  AIR_CIR_ALIAS_NONE       = 0,
  AIR_CIR_ALIAS_SSA        = 1,
  AIR_CIR_ALIAS_EXACT_HOME = 2,
  AIR_CIR_ALIAS_MAY        = 3,
  AIR_CIR_ALIAS_REG        = 4,
  AIR_CIR_ALIAS_BARRIER    = 5,
} AirCirAliasKind;

typedef struct {
  uint32_t from;      /* earlier node ID in execution order */
  uint32_t to;        /* later node ID in execution order */
  uint16_t kinds;     /* AIR_CIR_DEP_* bitmask */
  uint8_t min_order;  /* strongest AirCirMemOrder constraining this edge */
  uint8_t alias_kind; /* AirCirAliasKind */
} AirCirHazardEdge;

/* Apter-64 columnar bitmask DAG view for a block of <= 64 nodes (zero alloc). */
enum { AIR_CIR_HAZARD_MASK_MAX = 64 };

typedef struct {
  uint64_t raw[AIR_CIR_HAZARD_MASK_MAX];
  uint64_t war[AIR_CIR_HAZARD_MASK_MAX];
  uint64_t waw[AIR_CIR_HAZARD_MASK_MAX];
  uint64_t barrier[AIR_CIR_HAZARD_MASK_MAX];
  uint64_t preds[AIR_CIR_HAZARD_MASK_MAX];
  uint64_t succs[AIR_CIR_HAZARD_MASK_MAX];
  uint32_t node_ids[AIR_CIR_HAZARD_MASK_MAX];
  uint8_t count;
} AirCirHazardMasks64;

/* Op-specific AirCirNode.node_flags, valid on typed integer arithmetic.
 * No global wrap mode: a producer proved the particular operation cannot wrap. */
enum { AIR_CIR_ARITH_NUW = 1u << 0 };

/* ---- Side-table descriptors (calls, switches, inline asm, blocks) ---- */
enum {
  AIR_CIR_CALL_NONE           = 0u,
  AIR_CIR_CALL_RETURNS_TWICE  = 1u << 0,
  AIR_CIR_CALL_VARIADIC       = 1u << 1,
  AIR_CIR_CALL_MS_ABI         = 1u << 2,
  AIR_CIR_CALL_TEMPLEOS_ABI   = 1u << 3,
  AIR_CIR_CALL_PRIVATE_DIRECT = 1u << 4,
  AIR_CIR_CALL_LTO_CANDIDATE  = 1u << 5,
  AIR_CIR_CALL_NO_PROTOTYPE   = 1u << 6,
  AIR_CIR_CALL_PURE           = 1u << 7, /* no memory writes / pure leaf */
};

/* Per-argument ABI placement computed from the producer register file's
 * argument-register counts (air/abi_profile.h). MEMORY means the argument
 * needs a by-value memory slot; STACK means the registers for its class are
 * exhausted. */
typedef enum {
  AIR_CIR_ARG_ABI_NONE   = 0,
  AIR_CIR_ARG_ABI_GPR    = 1,
  AIR_CIR_ARG_ABI_FPR    = 2,
  AIR_CIR_ARG_ABI_STACK  = 3,
  AIR_CIR_ARG_ABI_MEMORY = 4,
} AirCirArgAbi;

typedef struct {
  uint32_t arg_start;
  uint32_t nargs;
  uint32_t nfixed;
  uint16_t flags; /* AIR_CIR_CALL_* */
  uint16_t lto_sig;
  const char *callee_sym; /* NULL for indirect call */
  /* Variadic tail summary: placement of arguments [nfixed, nargs) so a
   * backend can pass them directly in ABI registers instead of first
   * materializing a per-call memory vector. Only meaningful when
   * (flags & AIR_CIR_CALL_VARIADIC). */
  uint8_t vararg_gpr;
  uint8_t vararg_fpr;
  uint8_t vararg_stack;
} AirCirCallDesc;

typedef struct {
  uint64_t key;
  uint64_t span;
  uint32_t target_block;
} AirCirSwitchCase;

typedef struct {
  uint32_t case_start;
  uint32_t count;
  uint32_t fallback_block;
} AirCirSwitchDesc;

typedef struct {
  const char *text;
  uint64_t clobber_gpr_mask;
  uint32_t clobber_fpr_mask;
  uint8_t is_volatile;
  uint8_t is_extended;
  uint8_t clobbers_memory;
  uint8_t clobbers_flags;
  uint32_t serial;
} AirCirAsmDesc;

typedef struct {
  uint32_t id;          /* 1-based block ID */
  uint32_t first_order; /* inclusive index in arena->order[] (0 if empty) */
  uint32_t last_order;  /* inclusive index in arena->order[] (0 if empty) */
  uint32_t term_node;   /* terminating node ID (0 if open/unterminated) */
  uint32_t succ[2];     /* successor block IDs (0 if unused) */
  uint8_t nsucc;
  uint8_t pad[3];
  uint32_t source_block_id;
  /* Range of this block's edges in arena->hazards[], filled by
     air_cir_analyze_hazards().  Edges are produced block by block, so a
     certificate does not have to rescan the whole function's graph. */
  uint32_t hazard_first;
  uint32_t hazard_count;
} AirCirBlock;

/* ---- Core Apter CIR Node (fixed-size record inside 256-node slabs) ---- */
typedef struct AirCirNode {
  /* Hot navigation (matches c/cir.h Apter slab access pattern) */
  int32_t idx;       /* 1-based stable arena index (0 = sentinel) */
  int32_t order_pos; /* position in arena->order[] (-1 until emitted/tombstoned) */
  uint32_t block;    /* 1-based owning block ID (0 = flat/unblocked) */
  int32_t next;      /* next node in physical chain */
  int32_t prev;      /* previous node in physical chain */

  /* Operands (up to 3 arena node IDs; 0 = unused; variable args in calls[]) */
  int32_t a;
  int32_t b;
  int32_t c; /* for BLOCK_VALUE LOAD: reaching stored value node, before storage normalization */

  /* Opcode, sub-opcode, dialect, cached effect/hazard summary */
  uint16_t op;           /* AirCirOp */
  uint8_t subop;         /* AirCirAtomicOp / bit-intrinsic / overflow / BMI subop */
  uint8_t dialect;       /* AirCirDialect */
  uint8_t mem_effect;    /* AIR_CIR_MEM_* */
  uint8_t mem_order;     /* AirCirMemOrder */
  uint16_t ctrl_effect;  /* AIR_CIR_CTRL_* */
  uint16_t hazard_flags; /* AIR_CIR_HAZ_* */
  uint16_t node_flags;   /* call_flags / op-specific flags */

  /* Explicit value type and storage type */
  AirCirType value_type;
  AirCirType storage_type;

  /* Storage home & producer provenance */
  uint32_t home_id;   /* 1-based index into arena->homes[] (0 = unknown/none) */
  uint32_t aux_index; /* side-table index (calls[], switches[], asms[]) */
  uint32_t source_id; /* producer-local node/value ID (CirId or HolyC idx) */
  uint32_t line;      /* source line */

  /* Inline scalar/target/symbol payload */
  uint64_t imm;
  uint64_t imm_hi; /* high bits (f80/128), alignment, or secondary target */
  const char *sym; /* borrowed symbol/label name when applicable */
} AirCirNode;

typedef struct AirCirChunk {
  AirCirNode node[AIR_CIR_CHUNK_SZ];
} AirCirChunk;

typedef struct AirCirArena {
  /* Apter chunked slab storage (mirrors c/cir.h CIRArray layout) */
  AirCirChunk **chunk;
  int32_t n;
  int32_t cap;
  int32_t nchunk;
  int32_t chunk_cap;
  int32_t *order;  /* dense execution-order list of live node IDs; order[0] = 0 */
  int32_t n_order;
  int32_t order_cap;

  /* Side tables */
  AirCirBlock *blocks;
  uint32_t nblocks, block_cap;
  AirCirStorageHome *homes;
  uint32_t nhomes, home_cap;
  AirCirCallDesc *calls;
  uint32_t ncalls, call_cap;
  uint32_t *call_args;
  AirCirType *call_arg_types;
  uint8_t *call_arg_abi; /* AirCirArgAbi per call argument */
  uint32_t ncall_args, call_arg_cap;
  AirCirSwitchDesc *switches;
  uint32_t nswitches, switch_cap;
  AirCirSwitchCase *switch_cases;
  uint32_t nswitch_cases, switch_case_cap;
  AirCirAsmDesc *asms;
  uint32_t nasms, asm_cap;
  AirCirHazardEdge *hazards;
  uint32_t nhazards, hazard_cap;

  uint8_t dialect;         /* primary producer dialect */
  uint8_t target;          /* AirCirTarget: register file for call effects */
  uint8_t hazards_valid;   /* 1 after air_cir_analyze_hazards() */
  uint8_t hazards_by_block; /* AirCirBlock hazard ranges are current */
  uint8_t order_dirty;     /* 1 if nodes added/removed since last rebuild */
} AirCirArena;

/* Single-slab fast path: 99%+ of functions fit in chunk[0] alone. */
static inline AirCirNode *air_cir_node(const AirCirArena *a, int32_t i) {
  uint32_t u = (uint32_t)i;
  if (__builtin_expect(a->nchunk == 1, 1))
    return &a->chunk[0]->node[u];
  return &a->chunk[u >> AIR_CIR_CHUNK_BITS]->node[u & AIR_CIR_CHUNK_MASK];
}

/* ---- Type constructors & queries ---- */
static inline AirCirType air_cir_type_void(void) {
  return (AirCirType){.kind = AIR_CIR_TY_VOID, .align = 1};
}

static inline AirCirType air_cir_type_int(uint32_t bits, bool is_unsigned) {
  uint32_t bytes = bits <= 8 ? 1u : bits <= 16 ? 2u : bits <= 32 ? 4u : bits <= 64 ? 8u : 16u;
  return (AirCirType){
    .kind = AIR_CIR_TY_INT,
    .flags = is_unsigned ? AIR_CIR_TF_UNSIGNED : AIR_CIR_TF_NONE,
    .bits = bits,
    .size = bytes,
    .align = bytes <= 8 ? bytes : 8u,
  };
}

static inline AirCirType air_cir_type_bool(void) {
  return (AirCirType){
    .kind = AIR_CIR_TY_INT,
    .flags = AIR_CIR_TF_UNSIGNED | AIR_CIR_TF_BOOL,
    .bits = 1,
    .size = 1,
    .align = 1,
  };
}

static inline AirCirType air_cir_type_float(uint32_t bits) {
  uint32_t bytes = bits == 32 ? 4u : bits == 64 ? 8u : 16u;
  return (AirCirType){
    .kind = AIR_CIR_TY_FLOAT,
    .bits = bits,
    .size = bytes,
    .align = bytes,
  };
}

static inline AirCirType air_cir_type_ptr(void) {
  return (AirCirType){
    .kind = AIR_CIR_TY_PTR,
    .flags = AIR_CIR_TF_UNSIGNED,
    .bits = 64,
    .size = 8,
    .align = 8,
  };
}

static inline bool air_cir_type_is_fp(AirCirType t) {
  return t.kind == AIR_CIR_TY_FLOAT;
}

static inline bool air_cir_type_is_ptr(AirCirType t) {
  return t.kind == AIR_CIR_TY_PTR;
}

static inline bool air_cir_type_is_int(AirCirType t) {
  return t.kind == AIR_CIR_TY_INT || t.kind == AIR_CIR_TY_BOOL;
}

static inline bool air_cir_type_is_unsigned(AirCirType t) {
  return t.kind == AIR_CIR_TY_PTR || (t.flags & AIR_CIR_TF_UNSIGNED) != 0;
}

static inline bool air_cir_type_is_scalar_int_or_ptr(AirCirType t) {
  if (t.kind == AIR_CIR_TY_PTR)
    return t.bits == 64 && t.size == 8;
  return air_cir_type_is_int(t) && t.bits > 0 && t.bits <= 64;
}

static inline AirType air_cir_type_to_air_word(AirCirType t, AirType default_int_carrier) {
  if (t.kind == AIR_CIR_TY_FLOAT)
    return t.bits == 32 ? AIR_F32 : AIR_F64;
  if (t.kind == AIR_CIR_TY_VOID)
    return AIR_U64;
  if (default_int_carrier == AIR_I64 || default_int_carrier == AIR_U64)
    return default_int_carrier;
  return air_cir_type_is_unsigned(t) ? AIR_U64 : AIR_I64;
}

static inline AirCirType air_cir_type_from_air(AirType t) {
  switch (t) {
  case AIR_I8:   return air_cir_type_int(8, false);
  case AIR_U8:   return air_cir_type_int(8, true);
  case AIR_I16:  return air_cir_type_int(16, false);
  case AIR_U16:  return air_cir_type_int(16, true);
  case AIR_I32:  return air_cir_type_int(32, false);
  case AIR_U32:  return air_cir_type_int(32, true);
  case AIR_I64:  return air_cir_type_int(64, false);
  case AIR_U64:  return air_cir_type_int(64, true);
  case AIR_F32:  return air_cir_type_float(32);
  case AIR_F64:  return air_cir_type_float(64);
  case AIR_BOOL: return air_cir_type_bool();
  default:       return air_cir_type_void();
  }
}

/* Map HolyC RT_* raw types (runtime/core/aiwn_hash.h contract) into AirCirType.
 * Numeric values match runtime/core/aiwn_hash.h:
 *   RT_U0=-1, RT_UNDEF=0, RT_I8i=1, RT_U8i=2, RT_I16i=3, RT_U16i=4,
 *   RT_I32i=5, RT_U32i=6, RT_I64i=7, RT_U64i=8, RT_PTR=9, RT_F64=10,
 *   RT_FUNC=11, RT_F32=12, RT_P32=15, RT_P64=16. */
static inline AirCirType air_cir_type_from_holyc_raw(int32_t raw) {
  switch (raw) {
  case -1: return air_cir_type_void();
  case 1:  return air_cir_type_int(8, false);
  case 2:  return air_cir_type_int(8, true);
  case 3:  return air_cir_type_int(16, false);
  case 4:  return air_cir_type_int(16, true);
  case 5:  return air_cir_type_int(32, false);
  case 6:  return air_cir_type_int(32, true);
  case 7:  return air_cir_type_int(64, false);
  case 8:  return air_cir_type_int(64, true);
  case 9:
  case 11: return air_cir_type_ptr();
  case 10: return air_cir_type_float(64);
  case 12: return air_cir_type_float(32);
  case 15: return air_cir_type_int(32, true); /* opaque posit32 bit-carrier */
  case 16: return air_cir_type_int(64, true); /* opaque posit64 bit-carrier */
  default: return air_cir_type_void();
  }
}

static inline bool air_cir_op_is_terminator(uint16_t op) {
  return op == AIR_CIR_OP_JUMP || op == AIR_CIR_OP_BRANCH ||
         op == AIR_CIR_OP_RETURN || op == AIR_CIR_OP_UNREACHABLE ||
         op == AIR_CIR_OP_INDIRECT_JUMP || op == AIR_CIR_OP_SWITCH;
}

static inline bool air_cir_mem_order_is_atomic(uint8_t ord) {
  return ord >= AIR_CIR_ORD_RELAXED && ord <= AIR_CIR_ORD_SIGNAL_FENCE;
}

/* ---- Arena lifecycle & construction API (implemented in src/cir.c) ---- */
void air_cir_init(AirCirArena *a, AirCirDialect dialect);
void air_cir_reset(AirCirArena *a, AirCirDialect dialect);
/* Select the producer's register-file/ABI family for call-clobber effects.
 * Refreshes cached effects of already-emitted nodes. */
void air_cir_set_target(AirCirArena *a, AirCirTarget target);
void air_cir_free(AirCirArena *a);
void air_cir_reserve(AirCirArena *a, int32_t extra);

/* Allocate a zeroed node at the tail of execution order (head->next is newest,
 * matching c/cir.h physical chain: head->prev is oldest / first in execution). */
AirCirNode *air_cir_new(AirCirArena *a, AirCirOp op, AirCirType value_type);
void air_cir_emit(AirCirArena *a, AirCirNode *n);
void air_cir_remove(AirCirArena *a, int32_t idx);
void air_cir_rebuild_order(AirCirArena *a);

/* Blocks & side tables */
uint32_t air_cir_block_add(AirCirArena *a, uint32_t source_block_id);
void air_cir_block_seal(AirCirArena *a, uint32_t block_id, int32_t term_node,
                        uint32_t succ0, uint32_t succ1, uint8_t nsucc);
uint32_t air_cir_home_add(AirCirArena *a, AirCirStorageHome home);
uint32_t air_cir_call_add(AirCirArena *a, AirCirCallDesc desc,
                          const uint32_t *args, const AirCirType *arg_types);
uint32_t air_cir_switch_add(AirCirArena *a, uint32_t fallback_block,
                            const AirCirSwitchCase *cases, uint32_t count);
uint32_t air_cir_asm_add(AirCirArena *a, AirCirAsmDesc desc);

/* Populate cached effect/hazard fields on a node after configuring its
 * operands, types, storage home, subop, and memory order. */
void air_cir_refresh_node_effects(const AirCirArena *a, AirCirNode *n);
AirCirEffects air_cir_compute_effects(const AirCirArena *a, const AirCirNode *n);
const char *air_cir_op_name(uint16_t op);

/* ---- Data-hazard analysis & verification ---- */
bool air_cir_analyze_hazards(AirCirArena *a);
bool air_cir_build_hazard_masks64(const AirCirArena *a, uint32_t block_id,
                                  AirCirHazardMasks64 *out);
/* Project one block's hazard graph onto AIR value ids and close it
 * transitively (air/hazard_certificate.h). cir_to_air is indexed by CIR node
 * id; a negative entry means the CIR node has no AIR value. `air` supplies the
 * value fingerprints used for revalidation (may be NULL in pure IR tests).
 * Requires air_cir_analyze_hazards() to have run. Returns false for blocks
 * larger than AIR_CERT_MAX_NODES or on allocation failure. */
bool air_cir_build_hazard_certificate(const AirCirArena *a, uint32_t block_id,
                                      const int32_t *cir_to_air,
                                      const AirFunction *air,
                                      AirCirHazardCertificate *out);
/* Free the certificate's heap storage and zero it. */
void air_cir_hazard_certificate_dispose(AirCirHazardCertificate *c);
/* Return true if node earlier_id and later_id (in the same block) have no
 * direct or transitive RAW/WAR/WAW/volatile/atomic/barrier/control hazard
 * preventing reordering. */
bool air_cir_may_reorder(const AirCirArena *a, int32_t earlier_id, int32_t later_id);
uint16_t air_cir_direct_hazard_kinds(const AirCirArena *a, int32_t from_id, int32_t to_id);

typedef struct {
  int32_t node_idx;
  uint32_t block_id;
  const char *message;
} AirCirVerifyError;

bool air_cir_validate(const AirCirArena *a, AirCirVerifyError *err);
void air_cir_dump(FILE *out, const AirCirArena *a);

/* ---- Shared typed CIR -> AIR lowering consumer ---- */
typedef struct {
  /* AIR_I64/AIR_U64 forces one integer carrier (HolyC uses AIR_I64);
   * AIR_TYPE_COUNT derives signed/unsigned carrier from node->value_type (C23). */
  AirType default_int_carrier;
  AirType cmp_result_type;    /* AIR_U64 (C23) or AIR_I64 (HolyC) */
  uint8_t normalize_narrow;   /* 1: canonicalize narrow (<64-bit) results (C23) */
  uint8_t use_x64_atomic_ops; /* 1: lower atomic load/store via AIR_X64_ATOMIC_* */
  uint8_t use_x64_seg_ops;    /* 1: lower FS/GS load/store via AIR_X64_SEG_* */
  uint8_t signed_nsw;         /* 1: tag signed ADD/SUB/MUL/NEG with AIR_FLAG_NSW */
  uint8_t native_i32;         /* 1: keep 32-bit integers on native AIR_I32/AIR_U32 */
  /* Optional multi-way terminator materialization (currently SWITCH). The
   * block ids in desc/cases are AirCirBlock ids; a producer maps them to its
   * own blocks. Return false to leave the terminator to the legacy path. */
  bool (*emit_switch)(void *ctx, unsigned value, const AirCirSwitchDesc *desc,
                      const AirCirSwitchCase *cases);
  /* Optional call materialization. arg_values are the already-lowered AIR
   * values for desc->nargs arguments (source order); the producer owns the
   * ABI classification and the AirFunction.calls[]/call_args[] side tables.
   * Return false to leave the call to the legacy path. */
  bool (*emit_call)(void *ctx, const AirCirCallDesc *desc,
                    const unsigned *arg_values, const uint8_t *arg_abi,
                    const AirCirType *arg_types, AirCirType result_type,
                    unsigned callee, unsigned *result_out);
} AirCirLowerPolicy;

/* Lower a control-flow terminator through the producer hooks in `policy`.
 * `value` is the already-lowered operand (switch selector). Returns true when
 * the terminator was materialized by a hook; false leaves it to the producer's
 * legacy terminator lowering. */
bool air_cir_lower_terminator(const AirCirArena *a, void *ctx,
                              const AirCirLowerPolicy *policy,
                              const AirCirNode *n, unsigned value);

/* Lower one call node through the producer's emit_call hook. `callee` is the
 * already-lowered callee address (0 for a direct symbol call) and arg_values
 * holds desc->nargs lowered arguments in source order. */
bool air_cir_lower_call(const AirCirArena *a, void *ctx,
                        const AirCirLowerPolicy *policy,
                        const AirCirNode *n, unsigned callee,
                        const unsigned *arg_values, unsigned *result_out);

static inline AirCirLowerPolicy air_cir_policy_c23_x64(void) {
  return (AirCirLowerPolicy){
    .default_int_carrier = AIR_TYPE_COUNT,
    .cmp_result_type = AIR_U64,
    .normalize_narrow = 1,
    .use_x64_atomic_ops = 1,
    .use_x64_seg_ops = 1,
  };
}

static inline AirCirLowerPolicy air_cir_policy_c23_generic(void) {
  return (AirCirLowerPolicy){
    .default_int_carrier = AIR_TYPE_COUNT,
    .cmp_result_type = AIR_U64,
    .normalize_narrow = 1,
    .use_x64_atomic_ops = 0,
    .use_x64_seg_ops = 0,
  };
}

static inline AirCirLowerPolicy air_cir_policy_holyc_x64(void) {
  return (AirCirLowerPolicy){
    .default_int_carrier = AIR_I64,
    .cmp_result_type = AIR_I64,
    .normalize_narrow = 0,
    .use_x64_atomic_ops = 1,
    .use_x64_seg_ops = 1,
  };
}

/* Lower one typed, effect-annotated AirCirNode (scalar integer/pointer
 * arithmetic, shifts, comparisons, and scalar loads/stores including volatile,
 * atomic, and segment-addressed forms) into AIR values via `emit`.
 *
 * Returns true if the node was handled (writing `*result_out`, 0 for stores),
 * or false if unsupported (leaving caller state untouched). */
bool air_cir_lower_node(void *ctx, AirScalarEmit emit,
                        const AirCirLowerPolicy *policy,
                        const AirCirNode *n, AirCirType lhs_type,
                        unsigned a, unsigned b, unsigned c,
                        unsigned *result_out);

/* Lower a control-flow terminator through the producer hooks in `policy`.
 * `value` is the already-lowered operand (switch selector). Returns true when
 * the terminator was materialized by a hook; false leaves it to the producer's
 * legacy terminator lowering. */
bool air_cir_lower_terminator(const AirCirArena *a, void *ctx,
                              const AirCirLowerPolicy *policy,
                              const AirCirNode *n, unsigned value);

/* Lower one call node through the producer's emit_call hook. `callee` is the
 * already-lowered callee address (0 for a direct symbol call) and arg_values
 * holds desc->nargs lowered arguments in source order. */
bool air_cir_lower_call(const AirCirArena *a, void *ctx,
                        const AirCirLowerPolicy *policy,
                        const AirCirNode *n, unsigned callee,
                        const unsigned *arg_values, unsigned *result_out);
