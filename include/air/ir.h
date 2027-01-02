/* Typed block IR. Scalar SSA values are local to a block. Explicit virtual
 * variables carry mutable state across blocks. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "air/hazard_certificate.h"
#include "abi_profile.h"
#include "features.h"

/* Native producer policy, not a scheduler/JIT tier or an ISA capability.
 * A zero-initialized AirFunction never selects these optional matchers.
 * Header-only consumers leave these optional matchers off by default. */
enum {
  /* Bit 0 belonged to the retired frame-XOR experiment; do not reuse it. */
  /* Bit 1 belonged to the retired narrow equality-load experiment. */
  /* Bit 2 belonged to the retired indexed label-table dispatch experiment. */
  /* C O3 AOT policy, independent of the scheduling tier. Requires REMAT. */
  AIR_X64_SELECT_GRAPH_LEAF_REMAT = 8u,
  AIR_X64_SELECT_LABEL_MASK = 16u,
  /* Explicit aggressive native AOT, individually suppressible. */
  AIR_X64_SELECT_PAIR_KEEP_X = 32u,
  /* Individually disable the aggressive AOT paired-stripe transform. */
  AIR_X64_SELECT_PAIR_TILE = 64u
};

#ifndef AIR_EXPERIMENTAL_E2K_SSA
#define AIR_EXPERIMENTAL_E2K_SSA 1
#endif
#ifndef AIR_EXPERIMENTAL_E2K_UNROLL
#define AIR_EXPERIMENTAL_E2K_UNROLL 1
#endif
#ifndef AIR_EXPERIMENTAL_E2K_PACKED
#define AIR_EXPERIMENTAL_E2K_PACKED 1
#endif

enum {
  AIR_VALUES = 128,
  AIR_BLOCKS = 32,
  AIR_BYTES = 8192,
  AIR_MAX_VALUES = 1u << 20,
  AIR_MAX_BLOCKS = 1u << 16,
  AIR_MAX_BYTES = 1u << 22
};

typedef enum {
  AIR_I64 = 0,
  AIR_U64 = 1,
  AIR_F64 = 2,
  AIR_BOOL = 3,
  AIR_F32 = 4,
  AIR_I8, AIR_U8, AIR_I16, AIR_U16, AIR_I32, AIR_U32,
  AIR_SVEC, /* unified vector type: vec_bytes=0 scalable (RVV/std::simd) or 16/32/64 lowered */
  AIR_TYPE_COUNT
} AirType;

static inline unsigned air_svec_elem_bytes(AirType t) {
  switch (t) {
  case AIR_I8:  case AIR_U8:  return 1;
  case AIR_I16: case AIR_U16: return 2;
  case AIR_I32: case AIR_U32: case AIR_F32: return 4;
  case AIR_I64: case AIR_U64: case AIR_F64: return 8;
  default: return 0;
  }
}

static inline unsigned air_int_width(AirType t) {
  switch (t) {
  case AIR_I8: case AIR_U8: return 8;
  case AIR_I16: case AIR_U16: return 16;
  case AIR_I32: case AIR_U32: return 32;
  case AIR_I64: case AIR_U64: return 64;
  default: return 0;
  }
}

static inline int air_int_signed(AirType t) {
  return t == AIR_I8 || t == AIR_I16 || t == AIR_I32 || t == AIR_I64;
}

typedef enum {
  AIR_CC_EQ = 0,
  AIR_CC_NE = 1,
  AIR_CC_SLT = 2,
  AIR_CC_SLE = 3,
  AIR_CC_SGT = 4,
  AIR_CC_SGE = 5,
  AIR_CC_ULT = 6,
  AIR_CC_ULE = 7,
  AIR_CC_UGT = 8,
  AIR_CC_UGE = 9
} AirCc;

/* The default argument promotions permit these ordinary scalars. Keep
 * pointer identity distinct from u64, and signed i32 extension explicit. */
typedef enum {
  AIR_VA_I32 = 1, AIR_VA_U32, AIR_VA_I64, AIR_VA_U64, AIR_VA_PTR, AIR_VA_F64
} AirVaArgKind;

/* F80 homes are 16-byte aligned storage with a 10-byte numeric payload.
 * LITERAL(a=dst,aux=exp/sign,imm=significand); BIN(a=dst,b=lhs,c=rhs);
 * FROM(a=dst,b=scalar); TO(a=src); CMP(a=lhs,b=rhs).
 * BIN/TO/FROM return dst or scalar respectively. NEG has c=b.
 * Native and VM refuse these pre-native semantic operations. */
typedef enum { AIR_F80_ADD=0,AIR_F80_SUB,AIR_F80_MUL,AIR_F80_DIV,AIR_F80_NEG } AirF80Bin;
typedef enum { AIR_F80_SIGNED=0,AIR_F80_UNSIGNED,AIR_F80_FLOAT,AIR_F80_TRUTH } AirF80Cast;
/* i128 binary/shift ops read two complete 16B homes before storing a
 * complete result; unary bin uses c=b. Shift rhs can be a word (flag set).
 * From/To retain exact signedness for integer/float conversions. */
typedef enum { AIR_I128_ADD=0,AIR_I128_SUB,AIR_I128_MUL,AIR_I128_UDIV,AIR_I128_SDIV,
  AIR_I128_UREM,AIR_I128_SREM,AIR_I128_AND,AIR_I128_OR,AIR_I128_XOR,AIR_I128_NEG,AIR_I128_NOT } AirI128Bin;
typedef enum { AIR_I128_SHL=0,AIR_I128_LSHR,AIR_I128_ASHR,AIR_I128_SHIFT_WORD=4 } AirI128Shift;
typedef enum { AIR_I128_SIGNED=0,AIR_I128_UNSIGNED,AIR_I128_FP_SIGNED,AIR_I128_FP_UNSIGNED,
  AIR_I128_TRUTH,AIR_I128_TRUNC } AirI128Cast;
typedef enum {
#define AIR_OPCODE(symbol, name) symbol,
#include "opcodes.def"
#undef AIR_OPCODE
  AIR_OP_COUNT
} AirOp;
static inline int air_is_f80_semantic(AirOp op) {
  return op>=AIR_F80_LITERAL && op<=AIR_F80_CMP;
}
static inline int air_is_i128_semantic(AirOp op) {
  return op>=AIR_I128_BIN && op<=AIR_I128_CMP;
}

typedef enum {
#define AIR_EXITCODE(symbol, name) symbol,
#include "exitcodes.def"
#undef AIR_EXITCODE
  AIR_EXIT_COUNT
} AirExit;

/* Two complete 16-byte reads then one write; alignment and overlap allowed. */
typedef enum { AIR_VEC_AND=0, AIR_VEC_OR=1, AIR_VEC_XOR=2 } AirVecBitOp;
/* Lane operations for AIR_V128_LANE_MEM. Addition/subtraction wrap inside
 * each lane; min/max honour the signedness in their name. */
typedef enum {
  AIR_LANE_AND=0, AIR_LANE_OR=1, AIR_LANE_XOR=2,
  AIR_LANE_ADD=3, AIR_LANE_SUB=4,
  AIR_LANE_MIN_S=5, AIR_LANE_MIN_U=6,
  AIR_LANE_MAX_S=7, AIR_LANE_MAX_U=8,
  AIR_LANE_SHL=9, AIR_LANE_SHR=10, AIR_LANE_SAR=11,
  /* Accumulate zero-extended 32-bit halves into 64-bit lanes. */
  AIR_LANE_ADDW32_LO=12, AIR_LANE_ADDW32_HI=13,
  AIR_LANE_MUL=14, /* low 16 bits of each lane product */
  /* PMADDWD, then sign-extend the low/high 32-bit halves into 64-bit
   * lanes and add them to the destination accumulator. */
  AIR_LANE_MADDW_LO=15, AIR_LANE_MADDW_HI=16,
  /* Bitwise (~lhs) & rhs for branchless masked blends. */
  AIR_LANE_ANDN=17,
  /* Mixed-width lane conversions. imm encodes src_w | (dst_w << 4) with
   * widths in {1,2,4,8}. WIDEN reads (vec_bytes/dst_w)*src_w bytes from b
   * and writes vec_bytes to a; NARROW reads vec_bytes from b and writes
   * (vec_bytes/src_w)*dst_w bytes to a. */
  AIR_LANE_WIDEN_Z=18, AIR_LANE_WIDEN_S=19, AIR_LANE_NARROW=20,
  /* Unsigned saturating subtraction (1- or 2-byte lanes: max(a-b, 0)). */
  AIR_LANE_SUBUS=21,
  /* IEEE-754 packed floating-point arithmetic (4-byte f32 or 8-byte f64 lanes). */
  AIR_LANE_FADD=22, AIR_LANE_FSUB=23, AIR_LANE_FMUL=24, AIR_LANE_FDIV=25,
  /* Broadcast one scalar lane from [b] (imm bytes) across all 16/32 bytes of [a]. */
  AIR_LANE_SPLAT=26,
  /* Lane-wise comparisons producing all-1s / all-0s masks (widths 1,2,4,8). */
  AIR_LANE_CMPEQ=27, AIR_LANE_CMPSGE=28, AIR_LANE_CMPSGT=29,
  /* Two qword pairs; all three 16-byte spans snapshotted before store.
   * D[j] += X[j^1] + Y[j] (PAIR_ADD64), or
   * D[j] += X[j^1] + lo32(X[j]^Y[j])*hi32(X[j]^Y[j]) (PAIR_MUL32).
   * Requires ACCUMULATE flag; these modes consume both b and c.
   * On a typed V128_LANE_RR these same lanes are pure contributions
   * from X,Y (no implicit D, no ACCUMULATE, 2 x u64 only). */
  AIR_LANE_PAIR_ADD64=30, AIR_LANE_PAIR_MUL32=31,
  /* Packed IEEE-754 min/max/sqrt, unpack, and intra-vector prefix scan / splat-last
   * for register-SSA V128/V256/V512 & AIR_SVEC ops (placed above the
   * AIR_LANE_ACCUMULATE=32 bit so memory-op flags stay disjoint). */
  AIR_LANE_FMIN=64, AIR_LANE_FMAX=65, AIR_LANE_FSQRT=66,
  AIR_LANE_SCAN_ADD=67, AIR_LANE_SPLAT_LAST=68,
  AIR_LANE_UNPACKLO=69, AIR_LANE_UNPACKHI=70,
  AIR_LANE_SHUFFLE=71, AIR_LANE_PERMUTE2F128=72, AIR_LANE_FCMP=73,
  AIR_LANE_BLENDV=74, AIR_LANE_I32_TO_F32=75, AIR_LANE_ROTL=76,
  AIR_LANE_FMA_EXACT=77, /* AIR_V256_FMADD_RR: never separate rounding fallback */
  AIR_LANE_SHUFFLE_BYTES=78, /* per 128b half: high control bit zeros, low nibble indexes */
  AIR_LANE_SHL_COUNT=79, AIR_LANE_SHR_COUNT=80, /* unsigned low-qword count; overshift zeros */
  AIR_LANE_PERMUTE_QWORDS=81 /* four independent 2-bit selectors over a 256-bit source */
} AirVecLaneOp;
enum { AIR_FMA_ALLOW_PACK = 1 }; /* AIR_FMA imm: producer promises nonobservable per-op FP traps */
enum { AIR_LANE_ACCUMULATE = 32, AIR_LANE_MEM_LE = 128, AIR_CMP_MASK_FP = 16, AIR_VEC_MEM_ALIGNED = 16 };
/* The explicit LE comparison contract retains the former x64 memory compare
 * byte order and target admission. Only EQ/SGE/SGT are valid with this flag. */
static inline unsigned air_lane_mem_kind(unsigned aux) {
  return aux & ~(unsigned)(AIR_LANE_ACCUMULATE | AIR_LANE_MEM_LE);
}
static inline int air_lane_mem_le(unsigned aux) {
  return (aux & AIR_LANE_MEM_LE) != 0;
}
static inline unsigned air_lane_compare_kind(unsigned code) {
  return ((code < 3u) | (code == 9u)) ? AIR_LANE_CMPEQ :
         code < 6u ? AIR_LANE_CMPSGE : AIR_LANE_CMPSGT;
}
static inline unsigned air_lane_compare_width(unsigned code) {
  return code == 9u ? 8u : (1u << (code % 3u));
}
#if AIR_EXPERIMENTAL_E2K_PACKED
/* Modulo arithmetic within each lane, never carries across lanes. The
 * memory op snapshots both 16-byte inputs before writing any destination
 * byte, including with overlap. imm=0 permits unaligned addresses; 16 is
 * a caller promise all three addresses are aligned to 16. Returns dst. */
typedef enum {
  AIR_VEC_ADD8, AIR_VEC_ADD16, AIR_VEC_ADD32, AIR_VEC_ADD64,
  AIR_VEC_SUB8, AIR_VEC_SUB16, AIR_VEC_SUB32, AIR_VEC_SUB64
} AirVecArithOp;
#endif

/* Provenance of an immediate or a sealed native address relocation.
 * The numeric immediate alone never identifies a symbol: a value is a symbol identity only when this tag says so. Keep the
 * tag disjoint from the value so no integer range can alias a symbol. */
typedef enum {
  AIR_SYMBOL_NONE = 0,
  /* Wasm object function-table identity. symbol_id is the Wasm module symbol
   * index; imm keeps the legacy encoded placeholder for consumers that do not
   * interpret the tag. Only the Wasm object emitter reads this kind. */
  AIR_SYMBOL_WASM_TABLE = 1,
  /* x86-64 ELF TLS offset relocation kinds carried on AIR_X64_ABS_ADDR32. */
  AIR_SYMBOL_X64_TLS_TPOFF = 2,
  AIR_SYMBOL_X64_TLS_GOTTPOFF = 3,
  /* Native ELF pointer-valued GOT load, carried on AIR_X64_ABS_ADDR32. */
  AIR_SYMBOL_X64_GOTPCRELX = 4
} AirSymbolKind;

/* Arithmetic wrap-guarantee & semantic flags carried on AirValue.flags.
 * Valid wrap flags on ADD, SUB, MUL, NEG, SHL; saturating/checked/exact flags
 * distinguish modes cleanly without inflating sizeof(AirValue). */
#define AIR_FLAG_NSW       (1u << 0) /* No Signed Wrap at value width */
#define AIR_FLAG_NUW       (1u << 1) /* No Unsigned Wrap at value width */
#define AIR_FLAG_NSW32     (1u << 2) /* No 32-bit Signed Wrap (on 64-bit carrier) */
#define AIR_FLAG_SAT       (1u << 3) /* Saturating integer arithmetic */
#define AIR_FLAG_CHECKED   (1u << 4) /* Checked overflow (paired with AIR_RESULT) */
#define AIR_FLAG_EXACT     (1u << 5) /* Exact division / FMA (no contraction) */
#define AIR_FLAG_CONTRACT  (1u << 6) /* Permitted FP contraction */
#define AIR_FLAG_CAS_WEAK  (1u << 7) /* Weak CAS (may fail spuriously on equality) */
#define AIR_VALUE_KNOWN_FLAGS (AIR_FLAG_NSW | AIR_FLAG_NUW | AIR_FLAG_NSW32)
#define AIR_VALUE_ALL_FLAGS   0xffu

static inline int air_op_allows_wrap_flags(AirOp op) {
  return op == AIR_ADD || op == AIR_SUB || op == AIR_MUL ||
         op == AIR_NEG || op == AIR_SHL || op == AIR_ADDC || op == AIR_SUBB;
}

/* Semantic operand forms encoded in AirValue.form (u16):
 *   bits [2:0] = AirFormKind (0=reg/val, 1=imm, 2=base+disp, 3=indexed, 4=mem-mem, 5=span)
 *   bits [4:3] = index scale log2 (0=x1, 1=x2, 2=x4, 3=x8)
 *   bits [6:5] = index extension (0=none/64, 1=zext32, 2=sext32, 3=zext16)
 *   bit  [7]   = has_index (1 if index operand active)
 *   bits [15:8]= sub-form hints (e.g. folded load into ALU operand) */
typedef enum {
  AIR_FORM_REG       = 0,
  AIR_FORM_IMM       = 1,
  AIR_FORM_BASE_DISP = 2,
  AIR_FORM_INDEXED   = 3,
  AIR_FORM_MEM_MEM   = 4,
  AIR_FORM_SPAN      = 5
} AirFormKind;

typedef enum {
  AIR_IDX_EXT_NONE   = 0,
  AIR_IDX_EXT_ZEXT32 = 1,
  AIR_IDX_EXT_SEXT32 = 2,
  AIR_IDX_EXT_ZEXT16 = 3
} AirIdxExt;

enum {
  AIR_FORM_FLAG_FOLDED_MEM = 1u << 8
};

static inline uint16_t air_form_pack(AirFormKind kind, unsigned scale_log2,
                                     AirIdxExt idx_ext, int has_index) {
  return (uint16_t)(((unsigned)kind & 7u) |
                    ((scale_log2 & 3u) << 3) |
                    (((unsigned)idx_ext & 3u) << 5) |
                    ((has_index ? 1u : 0u) << 7));
}
static inline AirFormKind air_form_kind(uint16_t form) { return (AirFormKind)(form & 7u); }
static inline unsigned air_form_scale_log2(uint16_t form) { return (form >> 3) & 3u; }
static inline unsigned air_form_scale(uint16_t form) { return 1u << ((form >> 3) & 3u); }
static inline AirIdxExt air_form_idx_ext(uint16_t form) { return (AirIdxExt)((form >> 5) & 3u); }
static inline int air_form_has_index(uint16_t form) { return (form >> 7) & 1u; }

/* Modes for CISC & z/Architecture-inspired opcodes (carried in AirValue.mode). */
typedef enum { AIR_MODE_UNSIGNED = 0, AIR_MODE_SIGNED = 1 } AirSignMode;
typedef enum { AIR_ROT_LEFT = 0, AIR_ROT_RIGHT = 1 } AirRotMode;
typedef enum { AIR_FIELD_EXTRACT_U = 0, AIR_FIELD_EXTRACT_S = 1, AIR_FIELD_INSERT = 2 } AirFieldMode;
typedef enum { AIR_TEST_ANY = 0, AIR_TEST_ALL = 1, AIR_TEST_NONE = 2 } AirTestMode;
typedef enum { AIR_MEMLOGIC_AND = 0, AIR_MEMLOGIC_OR = 1, AIR_MEMLOGIC_XOR = 2 } AirMemLogicMode;

typedef enum {
  AIR_AS_FLAT   = 0,
  AIR_AS_FRAME  = 1,
  AIR_AS_GLOBAL = 2,
  AIR_AS_FS     = 3,
  AIR_AS_GS     = 4,
  AIR_AS_TLS    = 5
} AirAddrSpace;

typedef enum {
  AIR_ORD_NONE    = 0,
  AIR_ORD_RELAXED = 1,
  AIR_ORD_ACQUIRE = 2,
  AIR_ORD_RELEASE = 3,
  AIR_ORD_ACQ_REL = 4,
  AIR_ORD_SEQ_CST = 5,
  AIR_ORD_SIGNAL  = 6
} AirMemOrder;

enum {
  AIR_ACCESS_SIGNED      = 1u << 0,
  AIR_ACCESS_FLOAT       = 1u << 1,
  AIR_ACCESS_VOLATILE    = 1u << 2,
  AIR_ACCESS_ATOMIC      = 1u << 3,
  AIR_ACCESS_NON_FAULT   = 1u << 4,
  AIR_ACCESS_NONTEMPORAL = 1u << 5,
  AIR_ACCESS_PRIVATE     = 1u << 6,
  AIR_ACCESS_INVARIANT   = 1u << 7
};

/* Interned memory access descriptor stored in AirFunction.accesses[] (1-based). */
typedef struct {
  uint8_t width;        /* storage width in bytes (1,2,4,8,10,16,32,64) */
  uint8_t align;        /* power-of-two alignment in bytes (0 = default/unaligned) */
  uint8_t addr_space;   /* AirAddrSpace */
  uint8_t order;        /* AirMemOrder (success order for CAS) */
  uint8_t fail_order;   /* failure order for CAS */
  uint8_t flags;        /* AIR_ACCESS_* */
  uint16_t reloc_kind;  /* optional AirSymbolKind */
  uint32_t obj_id;      /* 1-based index into f->obj_facts[], or 0 */
  uint32_t type_tag;    /* source TBAA / alias class tag */
} AirMemAccess;

typedef struct {
  AirOp op;
  AirType type;
  unsigned a, b, c;
  int aux;
  uint64_t imm;
  int line;
  unsigned debug_location; /* opaque optional source location ID, zero means none */
  AirSymbolKind symbol_kind; /* zero: imm is an ordinary number */
  unsigned symbol_id;        /* symbol table index when symbol_kind != 0 */
  uint8_t vec_bytes;         /* AIR_SVEC width in bytes: 0=scalable, 16=V128, 32=V256, 64=V512 */
  uint8_t flags;             /* AIR_FLAG_* */
  uint16_t mode;             /* checked semantic mode (uses former struct tail padding) */
  uint16_t form;             /* semantic operand form AirFormKind + scale/ext */
  uint16_t access_id;        /* 1-based index into AirFunction.accesses[], 0 = legacy aux */
} AirValue;
_Static_assert(sizeof(AirValue) == 56, "AirValue retains 56-byte size (zero growth)");

/* Displacement helper for BASE_DISP / INDEXED / ADDR_INDEX forms.
 * Low 32 bits of imm carry signed displacement bits for indexed store/load. */
static inline int32_t air_val_disp(const AirValue *v) {
  return (int32_t)(uint32_t)(v->imm & 0xffffffffu);
}
static inline void air_val_set_disp(AirValue *v, int32_t disp) {
  v->imm = (v->imm & UINT64_C(0xffffffff00000000)) | (uint32_t)disp;
}

static inline int air_val_has_nsw32(const AirValue *v) {
  if (!v) return 0;
  if (v->type == AIR_I32) return (v->flags & AIR_FLAG_NSW) != 0;
  return (v->flags & AIR_FLAG_NSW32) != 0;
}

/* Canonical dead-value scrubber: clears stale vector/FP types and operands so
 * downstream passes and backends never need ad-hoc AIR_NOP type-cleanup loops. */
static inline void air_make_nop(AirValue *v) {
  *v = (AirValue){.op = AIR_NOP, .type = AIR_U64};
}

/* The shared unary integer builtin descriptor. Mode widths are byte counts;
 * CTZ's BMI request records the existing explicit x86 ISA producer contract
 * (not a different mathematical operation). ROR is the sole immediate count.
 * These rows generate enum and immutable validation properties at build time.
 * Every mode has one GPR use, one GPR result and no memory/flag effect. */
#define AIR_WORD_BUILTIN_MODES(X) \
  X(POPCNT, 8,   0, 0, AIR_WORD_ZERO_VALUE) \
  X(CTZ, 4|8,   1, 0, AIR_WORD_ZERO_WIDTH) \
  X(BSR, 4|8,   0, 0, AIR_WORD_ZERO_UNDEF) \
  X(ROR, 4|8,   0, 1, AIR_WORD_ZERO_VALUE)
typedef enum {
#define AIR_WORD_KIND(name, widths, bmi, count, zero) AIR_WORD_OP_##name,
  AIR_WORD_BUILTIN_MODES(AIR_WORD_KIND)
#undef AIR_WORD_KIND
  AIR_WORD_OP_COUNT
} AirWordBuiltinKind;
enum { AIR_WORD_BUILTIN_REQUIRE_BMI = 1u<<24 };
typedef enum {AIR_WORD_ZERO_VALUE,AIR_WORD_ZERO_WIDTH,AIR_WORD_ZERO_UNDEF} AirWordZero;
typedef struct { unsigned char widths,bmi,count,zero; } AirWordBuiltinDesc;
static inline const AirWordBuiltinDesc *air_word_builtin_desc(AirWordBuiltinKind kind) {
  static const AirWordBuiltinDesc modes[AIR_WORD_OP_COUNT]={
#define AIR_WORD_DESC(name, widths, bmi, count, zero) [AIR_WORD_OP_##name]={widths,bmi,count,zero},
    AIR_WORD_BUILTIN_MODES(AIR_WORD_DESC)
#undef AIR_WORD_DESC
  };
  return (unsigned)kind<AIR_WORD_OP_COUNT?&modes[kind]:NULL;
}
static inline int air_word_builtin_mode(AirWordBuiltinKind kind,unsigned bytes,unsigned count) {
  return (int)(((unsigned)kind<<16)|(count<<8)|bytes);
}
static inline AirWordBuiltinKind air_word_builtin_kind(int aux) {
  return (AirWordBuiltinKind)(((unsigned)aux>>16)&255u);
}
static inline unsigned air_word_builtin_bytes(int aux) { return (unsigned)aux&255u; }
static inline unsigned air_word_builtin_count(int aux) { return ((unsigned)aux>>8)&255u; }
static inline bool air_word_builtin_requires_bmi(int aux) {
  return ((unsigned)aux&AIR_WORD_BUILTIN_REQUIRE_BMI)!=0;
}
static inline bool air_word_builtin_mode_valid(int aux) {
  unsigned kind=(unsigned)air_word_builtin_kind(aux), w=air_word_builtin_bytes(aux);
  unsigned count=air_word_builtin_count(aux);
  if(kind>=AIR_WORD_OP_COUNT || ((unsigned)aux&~UINT32_C(0x01ffffff)) ||
     (w!=2u&&w!=4u&&w!=8u))return false;
  const AirWordBuiltinDesc *mode=air_word_builtin_desc((AirWordBuiltinKind)kind);
  bool bmi=air_word_builtin_requires_bmi(aux);
  if(bmi&&!mode->bmi)return false;
  if(!((mode->widths|(bmi?2u:0u))&w))return false;
  return mode->count ? count && count < w*8u : count==0;
}
static inline bool air_word_builtin_is(const AirValue *v,AirWordBuiltinKind kind) {
  return v->op==AIR_WORD_BUILTIN && air_word_builtin_kind(v->aux)==kind;
}
static inline uint64_t air_word_builtin_ror(uint64_t a,int aux) {
  unsigned w=air_word_builtin_bytes(aux),n=air_word_builtin_count(aux);
  if(!air_word_builtin_mode_valid(aux)||air_word_builtin_kind(aux)!=AIR_WORD_OP_ROR)return 0;
  if(w==4){uint32_t x=(uint32_t)a;return (uint32_t)((x>>n)|(x<<(32-n)));}
  return (a>>n)|(a<<(64-n));
}

/* Identity fingerprint used to revalidate hazard certificates: a scheduled or
 * optimized AIR value must still be the one the certificate proved about. */
static inline uint64_t air_value_fingerprint(const AirValue *v) {
  return air_hazard_fingerprint((unsigned)v->op, (unsigned)v->type, v->a, v->b,
                                v->c, v->aux, v->imm);
}

/* AIR_LOAD/AIR_STORE aux: low nibble = width in bytes, bit 4 = sign
 * extension (load only), bit 5 = floating access, bit 6 = volatile.
 * Volatile accesses must happen exactly once if executed, in AIR memory/trap
 * order, at the given width. They neither expose nor clobber AirVar slots.
 * This is a compiler ordering constraint, not a CPU fence or atomic access.
 * The current executor contract is native x86-64, AArch64, RV64 and s390x.
 * This does not promise CPU ordering for MMIO or synchronization. */
enum { AIR_MEM_VOLATILE = 64 };
static inline int air_is_scalar_memory(AirOp op) {
  return op == AIR_LOAD || op == AIR_STORE;
}
static inline int air_mem_is_volatile(const AirValue *v) {
  return air_is_scalar_memory(v->op) && (v->aux & AIR_MEM_VOLATILE) != 0;
}
static inline int air_mem_has_unknown_mode(const AirValue *v) {
  return air_is_scalar_memory(v->op) && ((unsigned)v->aux & ~(63u | AIR_MEM_VOLATILE)) != 0;
}

/* Optional, semantics-free frontend hint on a full-width ADD: the constant
   operand is a source member displacement. Targets must validate the operands. */
#define AIR_ADD_FIELD_HINT 0x415302

static inline int air_exit_has_value(AirExit exit) {
  return exit == AIR_RET || exit == AIR_JNZ || exit == AIR_JMPI || exit == AIR_SWITCH;
}

enum {
  AIR_BLOCK_EXPLICIT_FALSE = 1u << 0,
  AIR_BLOCK_HAS_PARAMS     = 1u << 1, /* param_start..start holds AIR_PHI parameters */
  AIR_BLOCK_HAS_EDGES      = 1u << 2  /* edge_first indexes AirFunction.edge_arg_off[] */
};

/* 32-byte block header (eight u32 slots):
 *   start/end/result/target, packed exit+flags, param_start, target_false, edge_first.
 * Global dense IDs: zero valid, UINT32_MAX absent.
 * Edge e supplies edge_args[edge_arg_off[e]..edge_arg_off[e+1]) to the
 * destination parameter prefix. Block source lines live in AirFunction.block_lines[]. */
typedef struct {
  uint32_t start, end, result, target; /* SWITCH target indexes switches. */
  uint16_t exit;                       /* AirExit tag */
  uint16_t flags;                      /* AIR_BLOCK_* flags; 0 preserves legacy k+1 fallthrough */
  uint32_t param_start;                /* first parameter (AIR_PHI) in f->v[] when HAS_PARAMS */
  uint32_t target_false;               /* JNZ(false) target when flags & AIR_BLOCK_EXPLICIT_FALSE */
  uint32_t edge_first;                 /* first physical outgoing edge index when HAS_EDGES */
} AirBlock;
_Static_assert(sizeof(AirBlock) == 32, "AirBlock must remain 32 bytes (8 x u32)");

static inline uint32_t air_block_param_start(const AirBlock *b) {
  return (b->flags & AIR_BLOCK_HAS_PARAMS) ? b->param_start : b->start;
}

static inline uint32_t air_block_nparams(const AirBlock *b) {
  return (b->flags & AIR_BLOCK_HAS_PARAMS) && b->start >= b->param_start
             ? (b->start - b->param_start) : 0u;
}

static inline uint32_t air_block_edge_first(const AirBlock *b) {
  return (b->flags & AIR_BLOCK_HAS_EDGES) ? b->edge_first : UINT32_MAX;
}

static inline unsigned air_jnz_false(const AirBlock *b, unsigned k) {
  return (b->flags & AIR_BLOCK_EXPLICIT_FALSE) ? b->target_false : k + 1u;
}

static inline void air_block_set_jnz(AirBlock *b, unsigned cond,
                                     unsigned yes, unsigned no) {
  b->exit = AIR_JNZ;
  b->result = cond;
  b->target = yes;
  b->target_false = no;
  b->flags |= AIR_BLOCK_EXPLICIT_FALSE;
}

static inline void air_block_set_jnz_false(AirBlock *b, unsigned no) {
  b->target_false = no;
  b->flags |= AIR_BLOCK_EXPLICIT_FALSE;
}

static inline void air_block_clear_jnz_false(AirBlock *b) {
  b->target_false = 0;
  b->flags &= (uint16_t)~AIR_BLOCK_EXPLICIT_FALSE;
}

static inline int air_block_has_backedge(const AirBlock *b, unsigned k) {
  if (b->exit == AIR_JMP) return b->target <= k;
  if (b->exit == AIR_JNZ)
    return b->target <= k || air_jnz_false(b, k) <= k;
  return 0;
}

static inline int air_block_targets_entry(const AirBlock *b, unsigned k) {
  if (b->exit == AIR_JMP) return b->target == 0;
  if (b->exit == AIR_JNZ)
    return b->target == 0 || air_jnz_false(b, k) == 0;
  return 0;
}

/* Disjoint inclusive intervals in signed 64-bit key order. A singleton
 * has span == 0; span is the unsigned distance from key to the last key.
 * Holes and misses go to default_block. */
typedef struct {
  uint64_t key;
  unsigned block;
  uint64_t span;
} AirSwitchCase;

typedef struct {
  unsigned start, count, default_block;
} AirSwitch;

typedef struct {
  AirType type;
  unsigned uses;
  uint8_t vec_bytes; /* AIR_SVEC width in bytes: 0=scalable, 16=V128, 32=V256, 64=V512 */
} AirVar;

/* Concrete vector byte width of a lowered AIR_SVEC value or AirVar (16/32/64).
 * Producers targeting fixed 128-bit register-SSA that leave vec_bytes==0
 * default to 16 bytes after ISA lowering. */
static inline unsigned air_val_vec_bytes(const AirValue *v) {
  if (!v || v->type != AIR_SVEC) return 0;
  return v->vec_bytes ? (unsigned)v->vec_bytes : 16u;
}
static inline unsigned air_var_vec_bytes(const AirVar *vr) {
  if (!vr || vr->type != AIR_SVEC) return 0;
  return vr->vec_bytes ? (unsigned)vr->vec_bytes : 16u;
}

typedef struct {
  unsigned size, align; /* nonzero size supplies a SysV stack-by-value block */
} AirStackArg;
/* SysV MEMORY-class arguments occupy eightbyte slots; their base, not
 * just the first word of the call frame, must meet the type's alignment.
 * Keep raw descriptor sizes/padding inside the existing 16 MiB area budget. */
enum { AIR_SYSV_ARG_AREA_LIMIT = 1u << 24 };
static inline unsigned air_sysv_arg_slot(unsigned slot, unsigned align) {
  unsigned mask = align > 8 ? align / 8 - 1 : 0;
  return (slot + mask) & ~mask;
}
static inline int air_sysv_stack_arg_valid(AirStackArg arg) {
  return arg.align && !(arg.align & (arg.align - 1)) &&
         arg.align <= AIR_SYSV_ARG_AREA_LIMIT && arg.size <= AIR_SYSV_ARG_AREA_LIMIT;
}
static inline int air_sysv_stack_arg_budget(AirStackArg arg, unsigned *used) {
  unsigned pad = arg.align > 16 ? arg.align : 16;
  if (!air_sysv_stack_arg_valid(arg) || *used > AIR_SYSV_ARG_AREA_LIMIT - pad ||
      arg.size > AIR_SYSV_ARG_AREA_LIMIT - pad - *used) return 0;
  *used += arg.size + pad;
  return 1;
}
/* SysV XMM128 arguments are addresses of 16 bytes, not scalar FP values.
 * AIR_ARG likewise yields an address to the callee's private register home. */
enum { AIR_ARG_F64=1, AIR_ARG_XMM128=2, AIR_ARG_YMM256=3, AIR_ARG_ZMM512=4 };
static inline unsigned air_x64_vec_arg_bytes(unsigned a) {
  return a==AIR_ARG_XMM128?16u:a==AIR_ARG_YMM256?32u:a==AIR_ARG_ZMM512?64u:0u;
}
typedef struct {
  unsigned val;
  uint8_t is_f64;
  AirStackArg on_stack;
} AirCallArg;

/* Two classes packed low-eightbyte first: 0 unused, 1 INTEGER, 2 SSE.
 * Register-class aggregate results use a private padded 16-byte home.
 * Whole marker 3 means scalar x87 ST0 (a 10-byte payload); 7 means
 * COMPLEX_X87, with ST0/ST1 at offsets 0/16 of a 32-byte home. The whole
 * marker SSE128 means SSE/SSEUP returned together in XMM0.
 * These are not eightbyte classes. All forms are x86-64 SysV only. */
enum { AIR_ABI_INTEGER=1, AIR_ABI_SSE=2, AIR_ABI_X87=3, AIR_ABI_COMPLEX_X87=7, AIR_ABI_SSE128=16, AIR_ABI_AVX256=32, AIR_ABI_ZMM512=64 };
static inline unsigned air_x64_vec_abi_bytes(unsigned abi){
  return abi==AIR_ABI_SSE128?16u:abi==AIR_ABI_AVX256?32u:abi==AIR_ABI_ZMM512?64u:0u;
}
static inline unsigned air_x64_vec_arg_class(unsigned abi){
  return abi==AIR_ABI_ZMM512?AIR_ARG_ZMM512:abi==AIR_ABI_AVX256?AIR_ARG_YMM256:AIR_ARG_XMM128;
}
static inline unsigned air_x64_result_home_bytes(unsigned abi){
  return abi==AIR_ABI_ZMM512?64u:abi==AIR_ABI_AVX256||abi==AIR_ABI_COMPLEX_X87?32u:16u;
}
static inline unsigned air_x87_result_slots(unsigned abi) {
  return abi==AIR_ABI_COMPLEX_X87?2u:abi==AIR_ABI_X87?1u:0u;
}
typedef struct {
  unsigned arg_start;
  unsigned nargs;
  uint8_t ret_f64;
  uint8_t is_vararg;
  uint8_t is_short;
  uint8_t has_vargc_val;
  uint8_t frame_read_only;  /* Frontend guarantees no writes to private frame slots. */
  uint8_t mem_read_only;    /* Frontend proves callee writes zero observable memory. */
  uint8_t is_self_tail;     /* Frontend marks direct recursive call to current function. */
  uint8_t is_sibling_tail;  /* TCO pass marks tail-position call eligible for tail-jump. */
  int short_data_idx;
  int vargc_imm;
  unsigned vargc_val;
  uint8_t sysv_ret_abi;
  uint8_t x64_private_return; /* C producer: this call's fresh result home is directly returned. */
  int32_t sysv_ret_offset; /* logical frame offset of padded result home */
  /* Relocatable x86-64 ELF TLS access. A zero-argument AIR_CALL reserves a
     normal ABI call boundary; the ELF sequence supplies the TLS index in RDI.
     short_data_idx identifies __tls_get_addr, tls_gd_data_idx the TLS symbol. */
  uint8_t x64_skip_rax_setup; /* private no-SSE variadic callee does not read AL */
  uint8_t x64_ms_abi; /* outbound fixed-prototype integer/pointer Microsoft x64 edge */
  uint8_t x64_tls_gd;
  uint8_t musttail; /* producer requires a native transfer; never lower to call+ret */
  int tls_gd_data_idx;
  unsigned vararg_fixed; /* ABI slots before the default-promoted tail, including hidden sret */
  uint8_t ipra_valid;       /* Exact private-callee clobber masks below are valid. */
  uint8_t x64_preserve_none; /* former padding: 1=SysV to preserve_none, 2=both preserve_none */
  uint16_t ipra_clob_gpr;   /* Physical GPRs clobbered by callee (bits 0..15). */
  uint16_t ipra_clob_xmm;   /* Physical XMMs clobbered by callee (bits 0..15). */
} AirCall;

/* Zero a call descriptor before filling in the fields the producer sets.
 * AIR reads a field only when its owning flag is set, so an all-zero record is
 * the only safe default for an entry grown with malloc/realloc: leaving a
 * flag or index as heap garbage silently selects another ABI or pass path. */
static inline void air_call_init(AirCall *c) {
  if (c) *c = (AirCall){0};
}

/* Compiler-owned native fragments use the same opaque scheduling barrier as
 * authored assembly, but carry a kind rather than input bytes. The ELF
 * label marker publishes a relocation without emitting an instruction.
 * These fragments are x86-64 SysV-only. */
typedef enum {
  AIR_X64_FRAGMENT_NONE, AIR_X64_FRAGMENT_THREAD_FENCE,
  AIR_X64_FRAGMENT_SIGNAL_FENCE, AIR_X64_FRAGMENT_GNU_SETJMP,
  AIR_X64_FRAGMENT_GNU_LONGJMP, AIR_X64_FRAGMENT_ELF_LABEL
} AirX64Fragment;
typedef struct {
  const uint8_t *bytes;
  unsigned len;
  unsigned reloc_start;
  unsigned nrelocs;
  unsigned emit_off;
  uint8_t x64_fragment; /* AirX64Fragment; nonzero requires no raw bytes. */
  /* Declared or inferred effect contract. contract == 0 keeps the legacy
   * opaque treatment; consumers must stay conservative in that case. */
  uint8_t contract;
  uint8_t memory;        /* AIR_ASM_MEMORY_* */
  uint8_t flags_read;
  uint8_t flags_written;
  uint16_t gpr_inputs;
  uint16_t gpr_outputs;
  uint16_t gpr_clobbers;
  uint32_t fpr_clobbers;
  /* Unified operand classes: registers an operand is pinned to. A register
   * that is pinned or clobbered is never handed to another live value across
   * the asm; every other register stays free for the allocator. Zero keeps
   * the legacy treatment for frontends that do not describe operands. */
  uint16_t gpr_pinned;
  uint16_t fpr_pinned;
} AirRawAsm;
/* Contract 0 remains opaque and 1 remains an ordinary checked effect
 * contract. A GPR-only positive proof is a distinct contract, never a
 * formerly unused byte in the public descriptor. */
enum { AIR_ASM_CONTRACT_OPAQUE = 0, AIR_ASM_CONTRACT_CHECKED = 1,
       AIR_ASM_CONTRACT_GPR_ONLY = 2 };
enum { AIR_ASM_MEMORY_READ = 1, AIR_ASM_MEMORY_WRITE = 2 };
#define AIR_ASM_MEMORY_MASK (AIR_ASM_MEMORY_READ | AIR_ASM_MEMORY_WRITE)

/* Zero a raw-assembly descriptor before filling it in. A zero record is the
 * documented legacy treatment (opaque, no declared contract). */
static inline void air_raw_asm_init(AirRawAsm *a) {
  if (a) *a = (AirRawAsm){0};
}

static inline int air_raw_asm_gpr_only(const AirRawAsm *a) {
  return a->contract == AIR_ASM_CONTRACT_GPR_ONLY && !a->x64_fragment &&
         !a->fpr_clobbers && !a->fpr_pinned;
}

static inline int air_x64_elf_label(const AirRawAsm *a) {
  return a->x64_fragment == AIR_X64_FRAGMENT_ELF_LABEL && !a->bytes &&
         !a->len && a->nrelocs == 1;
}
enum {
  AIR_X64_CFI_REMEMBER = -4,
  AIR_X64_CFI_UNDEFINED_RETURN = -5,
  AIR_X64_CFI_RESTORE_STATE = -6
};

/* Optional ISA features promised by the target, never inferred from the
 * compiler host. AVX2 includes OS support for saving the YMM state;
 * E2K_QP is the E8C2/v5 quad-packed instruction set. */
enum {
  AIR_FEATURE_AVX2          = 1u << 0,
  AIR_FEATURE_SIMD128       = 1u << 1,
  AIR_FEATURE_E2K_QP        = 1u << 2,
  AIR_FEATURE_X64_FMA3_AOT  = 1u << 3,
  AIR_FEATURE_SSE4_1        = 1u << 4,
  AIR_FEATURE_FMA3          = 1u << 5,
  AIR_FEATURE_BMI1          = 1u << 6,
  AIR_FEATURE_BMI2          = 1u << 7,
  AIR_FEATURE_AVX512F       = 1u << 8,
  AIR_FEATURE_RELAXED_SIMD  = 1u << 9,
  AIR_FEATURE_ARM_LSE       = 1u << 10,
  AIR_FEATURE_ARM_SVE       = 1u << 11,
  AIR_FEATURE_RV_ZBA        = 1u << 12,
  AIR_FEATURE_RV_ZBB        = 1u << 13,
  AIR_FEATURE_RV_V          = 1u << 14,
  AIR_FEATURE_S390_Z196     = 1u << 15,
  AIR_FEATURE_S390_LOC2     = 1u << 16,
  AIR_FEATURE_S390_VX       = 1u << 17,
  AIR_FEATURE_S390_VXE      = 1u << 18,
  AIR_FEATURE_S390_VXE2     = 1u << 19,
  AIR_FEATURE_S390_VEF3     = 1u << 20,
  AIR_FEATURE_X64_POPCNT    = 1u << 21,
  AIR_FEATURE_X64_GFNI      = 1u << 22,
  AIR_FEATURE_S390_MI3      = 1u << 23,
  AIR_FEATURE_S390_MI4      = 1u << 24,
  AIR_FEATURE_X64_PCLMUL    = 1u << 25,
  AIR_FEATURE_S390_GS       = 1u << 26,
  AIR_FEATURE_S390_CUSE     = 1u << 27,
};
/* Every AIR_FEATURE_* bit is a distinct bit at or below the last one. */
#define AIR_FEATURE_KNOWN_MASK \
  ((uint32_t)AIR_FEATURE_S390_CUSE | ((uint32_t)AIR_FEATURE_S390_CUSE - 1u))
#if AIR_EXPERIMENTAL_E2K_SSA
enum { AIR_E2K_SSA_FRAME = 1u };
#endif
#if AIR_EXPERIMENTAL_E2K_UNROLL
enum { AIR_E2K_UNROLL_EXACT2 = 1u, AIR_E2K_UNROLL_EXACT4 = 3u };
#endif
#if AIR_EXPERIMENTAL_E2K_PACKED
enum {
  AIR_E2K_UNROLL_HARD = 128u, /* OR with a requested 2/4/8/16/32. */
  AIR_E2K_UNROLL_JIT_SMALL = 64u /* Bounded, exact2 and no ordinary memory. */
};
/* A packed burst extends the private, aligned frame operation only. Its
 * byte extent is a power of two from 32 to 512; 0/16 retain the original
 * single-snapshot access contracts. */
static inline int air_e2k_qp_burst(uint64_t bytes) {
  return bytes>=32 && bytes<=512 && !(bytes&(bytes-1));
}
#endif

/* Cover a comparison with whole vector reads. The last vector may overlap
 * its predecessor; repeated bits do not affect OR-of-differences. */
/*@ requires width == 16 || width == 32;
    requires width <= size <= 128;
    requires (integer)chunk * width < size;
    assigns \nothing;
    ensures 0 <= \result <= size - width;
    ensures \result == \min((integer)chunk * width,size - width);
    ensures (integer)(chunk+1) * width >= size ==> \result + width == size;
    ensures \forall integer byte; (integer)chunk * width <= byte < (integer)(chunk+1) * width &&
             byte < size ==> \result <= byte < \result + width;
*/
static inline unsigned air_cmp_chunk(unsigned chunk, unsigned size, unsigned width) {
  unsigned offset = chunk * width;
  return offset < size - width ? offset : size - width;
}

struct AirE2kStats;
struct AirE2kBlockMap;

enum {
  AIR_X64_OPT_VIRTUAL_SSA = 1u, AIR_X64_OPT_VIRTUAL_LICM = 2u,
  AIR_X64_OPT_PRIVATE_SCALE_LICM = 4u,
  /* Deprecated legacy x64 selector: AOT keeps full bidirectional scheduling
   * but skips e-graph rewriting. Superseded by AirFunction.native_schedule_full;
   * no production frontend sets this bit. Retained for API compatibility. */
  AIR_X64_OPT_NO_EGRAPH = 8u,
  /* Opt-in whole-function graph-coloring register allocation. The per-block
   * linear scan remains the default and the fallback when the graph model
   * declines a function. */
  AIR_X64_OPT_GRAPH_REGALLOC = 16u,
  /* The C AOT frontend can select the fast (is_aot=0) scheduling tier.
   * Keep an explicit graph choice independent of scheduling without
   * widening library JIT eligibility or changing its default. */
  AIR_X64_OPT_GRAPH_FAST_AOT = 32u,
  /* Recompute cheap spilled addresses at use. The global x86-64 allocator
   * can also form single-use addresses directly in call argument registers. */
  AIR_X64_OPT_REMAT = 64u,
  /* Thread CFG edges through transparent forwarder chains beyond the
   * always-on local forwarding, with a bounded number of rewrites. x86-64 only. */
  AIR_X64_OPT_CFG_THREAD = 128u,
  /* Apply the documented x64 cost table to SELECT: branch when cheaper,
   * and never speculate a call or memory-reading arm behind a cmov. x86-64 only. */
  AIR_X64_OPT_CMOV_COST = 256u,
  /* Promote private block-local frame slots to SSA values inside their
   * block. Zero keeps every local as ordinary frame memory. */
  AIR_X64_OPT_LOCAL_SLOTS = 512u,
  /* Emit one out-of-line function epilogue shared by all ordinary returns
   * instead of repeating the callee-save pops in every return block.
   * x86-64 only; also needs PGO block counts to prove a return cold. */
  AIR_X64_OPT_SHARED_EPILOGUE = 1024u,
  /* Opt-in V128 memory-home SSA (block_ssa.h). x86-64 only. */
  AIR_X64_OPT_VECTOR_SSA = 2048u,
  /* Prefer a dying scalar argument's outgoing SysV register, if already legal. */
  AIR_X64_OPT_CALL_AFFINITY = 4096u,
  /* Experimental named integer homes. This does not opt into SSA graph coloring. */
  AIR_X64_OPT_VAR_HOME_REUSE = 8192u,
  /* Keep blocks that became unreachable from the entry (bounded cleanup is
     on by default and renumbers blocks and values). */
  AIR_X64_OPT_NO_CFG_CLEANUP = 16384u,
  /* Opt-in I-cache-aware block layout (x64_icache_layout.h): chain hot blocks
   * by estimated frequency, sink cold ones, align hot loop headers.
   * x86-64 only. */
  AIR_X64_OPT_ICACHE_LAYOUT = 32768u
,
  /* Opt-in strict-alias facts: restrict-root disambiguation and redundant
   * load elimination. Off keeps the historical conservative behavior. */
  AIR_X64_OPT_STRICT_ALIAS = 65536u,
  /* AOT/hot tiers: whole-function linear scan with lifetime holes in place
   * of the per-block register scan. JIT/fast tiers keep the per-block scan. */
  AIR_X64_OPT_GLOBAL_REGALLOC = 131072u,
  /* Explicit aggressive native AOT policy. Ordinary -O3 still uses the
   * historical heavy_opt caps without selecting additional experiments. */
  AIR_X64_OPT_AGGRESSIVE_AOT = 1u << 18,
  /* A producer resolved its per-function optimization features explicitly.
   * Unmarked descriptors retain legacy producer behavior. This is not an
   * ISA capability or a scheduling/tier selector. */
  AIR_OPT_FEATURES = 1u << 22,
  /* Bounded, pressure-neutral effective-address reuse across integer memory consumers. */
  AIR_X64_OPT_MULTI_ADDRESS = 1u << 19,
  /* Explicit native AOT AirCross scalar snapshot reuse (x64 and A64).
   * A legacy per-function policy bit, not a wire feature or JIT default. */
  AIR_OPT_CROSS_SNAPSHOTS = 1u << 23,
  /* A producer certifies the ELF entry alignment byte in AirFunction.
   * Older binaries leave that byte as padding; it must never be inspected
   * unless this distinct bit is set. Not a user-facing layout switch. */
  AIR_X64_OPT_ICACHE_ELF_ENTRY = 1u << 25,
  /* Native ELF-entry-only selective 16B hot header padding experiment. */
  AIR_X64_OPT_ICACHE_SELECTIVE16 = 1u << 26,
  /* Separate cold single-entry loop preheader pilot. */
  AIR_X64_OPT_ICACHE_COLD16 = 1u << 27,
  /* Native ELF explicit-switch CFG planning; no opaque control flow. */
  AIR_X64_OPT_ICACHE_SWITCH = 1u << 28,
  /* Schedule only certified native C block-entry ELF label functions. */
  AIR_X64_OPT_LABEL_SCHED = 1u << 29,
  /* Local integer combines on certified block-entry ELF label functions. */
  AIR_X64_OPT_LABEL_COMBINE = 1u << 30,
  /* Explicit 16-byte single-address frame footprints; never a source type claim. */
  AIR_X64_OPT_VECTOR_AA = 1u << 31
};
/* Contiguous legacy bits through GLOBAL_REGALLOC, followed by sparse opt-ins. */
#define AIR_X64_OPT_KNOWN_MASK \
  ((uint32_t)AIR_X64_OPT_GLOBAL_REGALLOC | ((uint32_t)AIR_X64_OPT_GLOBAL_REGALLOC - 1u) | AIR_X64_OPT_AGGRESSIVE_AOT | AIR_OPT_FEATURES | AIR_X64_OPT_MULTI_ADDRESS | AIR_OPT_CROSS_SNAPSHOTS | AIR_X64_OPT_ICACHE_ELF_ENTRY | AIR_X64_OPT_ICACHE_SELECTIVE16 | AIR_X64_OPT_ICACHE_COLD16 | AIR_X64_OPT_ICACHE_SWITCH | AIR_X64_OPT_LABEL_SCHED | AIR_X64_OPT_LABEL_COMBINE | AIR_X64_OPT_VECTOR_AA)
/* Producer attestation in the unused immediate of a compiler-owned RAW_ASM
 * ELF label. Every indirect C jump targets one such label or an AIR_LADDR.
 * Unknown/untagged producers keep the all-block successor approximation.
 * Not an x64_opt_flags bit, and not a raw machine byte or relocation. */
#define AIR_X64_CLOSED_LABEL_MARK UINT64_C(0x4149524c424c3031)
#define AIR_X64_GRAPH_LABEL_MARK UINT64_C(0x4149524c424c3032)
#define AIR_X64_CLOSED_GRAPH_LABEL_MARK UINT64_C(0x4149524c424c3033)
typedef struct {
  unsigned ssa_slots, ssa_folds, ssa_dead, licm_hoists;
  /* Allocation decisions taken with PGO block weights (zero without a
   * profile): variables/frame slots promoted and whether the loop-weighted
   * path ran. Used to compare profiled vs unprofiled builds. */
  unsigned pgo_var_promoted, pgo_frame_promoted, pgo_loop_weighted;
  /* Promotions where the weighted choice disagreed with the unweighted
   * (frontend `uses`) ranking: the actual decisions the profile changed. */
  unsigned pgo_var_choice_changed;
  /* PGO block-layout effects: blocks whose physical position changed,
   * extra jumps inserted for broken fallthroughs, and branches inverted to
   * put a hot successor on the fallthrough path. */
  unsigned pgo_blocks_moved, pgo_extra_jmps, pgo_branch_inverted;
  /* I-cache-aware layout: aligned loop headers, total padding bytes and
   * fallthrough edges before/after the reordering. */
  unsigned icache_aligned, icache_pad_bytes;
  unsigned icache_fallthroughs, icache_fallthroughs_before;
  /* Cost-model output: weighted 64B line touches before/after, hot branch
   * target pairs sharing a 256B window before/after, and accepted moves. */
  double icache_line_cost, icache_line_cost_before;
  unsigned icache_btb, icache_btb_before, icache_btb_moves;
  /* Opt-in graph-coloring allocation: functions that attempted it and
   * functions where it committed (the rest stayed on the per-block scan). */
  unsigned graph_regalloc_tried, graph_regalloc_done;
  unsigned graph_merges, graph_home_defs, graph_call_splits, graph_max_degree;
  unsigned home_reused, home_indirect_sources, home_indirect_targets;
  unsigned remat_values, spill_slots, cfg_threads, cfg_blocks;
  /* Vector memory-home SSA: homes found, forwarded reads, dead copies. */
  unsigned vssa_homes, vssa_forwards, vssa_copies_dead, vssa_reg_phis;
  unsigned multi_address_groups, multi_address_uses;
  unsigned source_blocks_moved,source_inverted; /* never reported as measured PGO */
} AirX64OptStats;

/* Typed, caller-owned, source-only likelihood. Keeping it outside AirBlock
 * leaves the densely accessed block ABI untouched. A terminator or CFG
 * replacement that cannot establish matching edge identities loses the hint. */
typedef struct { unsigned target; int line; uint16_t taken; } AirSourceEdge;
typedef struct { unsigned nb; const AirSourceEdge *edge; } AirSourceHints;

/* CIR-to-AIR object-level provenance facts (stack objects and parameters).
 * Populated directly by the frontend to avoid re-discovery across passes. */
enum {
  AIR_OBJ_FRAME = 0, /* stack frame byte interval [offset, offset + size) */
  AIR_OBJ_PARAM = 1  /* incoming AIR_ARG slot (stored in size) */
};

enum {
  AIR_OBJ_NOALIAS     = 1u << 0, /* restrict / disjoint object permission */
  AIR_OBJ_NON_ESCAPED = 1u << 1, /* object address never escapes the function */
  AIR_OBJ_READONLY    = 1u << 2, /* object is never modified through this root */
  AIR_OBJ_ZEXT        = 1u << 3, /* guaranteed zero-extended from ext_bytes */
  AIR_OBJ_SEXT        = 1u << 4  /* guaranteed sign-extended from ext_bytes */
};

typedef struct {
  int32_t offset;    /* AIR_OBJ_FRAME: negative frame offset; AIR_OBJ_PARAM: 0 */
  uint32_t size;     /* AIR_OBJ_FRAME: object byte size; AIR_OBJ_PARAM: param slot */
  uint8_t kind;      /* AIR_OBJ_FRAME or AIR_OBJ_PARAM */
  uint8_t ext_bytes; /* 1/2/4 when AIR_OBJ_ZEXT or AIR_OBJ_SEXT is set */
  uint16_t flags;    /* AIR_OBJ_* bitmask */
} AirObjFact;

/* CIR-to-AIR per-call effect summary (indexed parallel to f->calls[]). */
enum {
  AIR_CALL_EFF_PURE           = 1u << 0, /* pure: no writes, no side effects */
  AIR_CALL_EFF_READONLY       = 1u << 1, /* writes zero observable memory */
  AIR_CALL_EFF_NO_FRAME_WRITE = 1u << 2, /* cannot write caller private frame */
  AIR_CALL_EFF_NOCAPTURE      = 1u << 3  /* does not capture pointer arguments */
};

typedef struct {
  uint32_t flags;          /* AIR_CALL_EFF_* bitmask */
  uint64_t nocapture_args; /* bit j=1: arg j does not escape (0 + EFF_NOCAPTURE = all) */
  uint64_t readonly_args;  /* bit j=1: arg j is not written through this call */
} AirCallEffect;

typedef struct AirFunction {
  AirValue *v;
  unsigned nv, vcap;
  AirBlock *block;
  unsigned nb, bcap;
  AirSwitch *switches;
  unsigned nswitches, switchcap;
  AirSwitchCase *switch_cases;
  unsigned nswitch_cases, switch_casecap;
  AirVar *vars;
  unsigned nvars, varcap;
  AirCall *calls;
  unsigned ncalls, callcap;
  AirCallArg *call_args;
  unsigned ncall_args, call_argcap;
  AirRawAsm *asms;
  unsigned nasms, asmcap;
  uint8_t *param_f64;
  /* Optional parallel array with argc entries: 1 marks an argument whose
   * C23 source parameter is `restrict`-qualified. It is a permission, not a
   * proof: alias consumers must still show that the pointer does not escape
   * before assuming it does not alias another object. */
  uint8_t *param_restrict;
  const AirStackArg *param_stack; /* optional array with argc entries */
  unsigned argc, param_cap;
  int ret_f64;
  uint8_t sysv_ret_abi; /* AIR_RET consumes the padded result's address */
  /* C definition has a true void result. A typed option alone is not proof.
   * Former padding; only read when the separate VOID_RETURN feature is set.
   * Not serialized; deferred snapshots clear it, same-function AOT trials
   * explicitly carry the original witness. */
  uint8_t c_void_result;
  /* Native C producer permits read-only literals after code and guarantees
   * at least eight-byte entry alignment. Former padding, feature 37 only. */
  uint8_t c_fp_literals;
  uint8_t c_preserve_none; /* 1=preserve_none via SysV shuffle, 2=native entry. Neither restores RBX/R12-R15. */
  int is_vararg;
  int is_aot;
  uint8_t enable_unroll; /* Run bounded known-trip loop unroll before codegen. */
  uint8_t heavy_opt;     /* Select the aggressive AOT bucket (Tier-3 caps). */
  int use_avx;
  uint8_t loop_idioms; /* Opt-in AIR loop-idiom recognition (cfg_loop_idiom.h). */
  uint8_t march_explicit; /* -march was given: gate ISA use on target_features. */
  uint8_t loop_vectorize; /* bit0: counted loops, bit1: experimental complete-pair reduction. */
  uint8_t loop_vectorize_unroll; /* Chunks per vector iteration; 0 keeps the AOT default. */
  uint16_t loop_vectorize_max_values; /* Per-transform code-growth cap; 0 keeps the default. */
  uint8_t loop_vectorize_max_loops; /* Loops per function; 0 keeps the default. */
  uint16_t loop_vectorize_max_total; /* Per-function code-growth budget. */
  uint8_t x64_skip_rax_setup; /* allow elision on proven private calls */
  /* Power-of-two ELF entry alignment in bytes, 1..64. Only read when
   * AIR_X64_OPT_ICACHE_ELF_ENTRY is set alongside ICACHE_LAYOUT: unmarked
   * producer records may contain arbitrary old padding in this byte.
   * Explicit X64_BUCKET_LAYOUT producer policy separately certifies this
   * same physical alignment without enabling the legacy planner. */
  uint8_t x64_icache_entry_align;
  uint32_t x64_opt_flags; /* AIR_X64_OPT_*; zero keeps the standard pipeline. */
  uint8_t native_schedule_full; /* AOT only: full native scheduler without e-graph. */
  uint8_t x64_select; /* AIR_X64_SELECT_*; per producer, not serialized. */
  AirX64IcacheTuning x64_icache_tuning; /* old padding: read only with ICACHE_TUNING */
  AirX64OptStats *x64_opt_stats; /* Optional borrowed pre-scheduler statistics. */
  /* Optional x64 encoder-native DWARF state stream. A negative register
     sets CFA (rsp-entry= -1, rsp-after-push= -2, rbp= -3) or is one of
     AIR_X64_CFI_* above. Zero offset for an ordinary register restores
     its initial rule. SIZE_MAX resets. */
  void (*x64_cfi)(void *,size_t,int,int);
  void *x64_cfi_context;
  void (*x64_debug)(void *,size_t,unsigned); /* emitted PC offset + source ID; SIZE_MAX resets */
  void *x64_debug_context;
  /* Optional placement-time bytes for a raw fragment. Called before copying
     the fragment, with its offset from the final function entry. */
  void (*x64_place_raw)(void *,unsigned,size_t,AirRawAsm *);
  void *x64_place_raw_context;
  int x64_frame_base_disp; /* output: final frame-base offset in rbp-relative x64 layout */
  uint8_t x64_clob_valid;  /* output: exact physical clobber summary populated by x64 emitter */
  uint16_t x64_clob_gpr;   /* output: physical GPRs clobbered (not saved/restored) */
  uint16_t x64_clob_xmm;   /* output: physical XMMs clobbered (not saved/restored) */
  uint8_t x64_gnu_setjmp; /* SysV raw receiver: restore all ABI saves, keep cross-block homes in memory. */
  uint8_t x64_realign_rsp; /* accept 8-byte incoming stack, keep outgoing stack 16-byte aligned */
  uint8_t x64_no_sse, x64_no_x87; /* prohibit compiler-generated FP/SIMD instructions */
  uint8_t use_cfg_analysis;  /* Enable bounded CFG refinement in RISC layout. */
  uint8_t cir_frame_private; /* #1: Frontend proved all local frame slots non-escaping. */
  uint32_t target_features;  /* AIR_FEATURE_*; zero keeps baseline ISA. */
  uint8_t has_setjmp;        /* Calls setjmp/getcontext: frame must outlive tail calls. */
  uint16_t e2k_code_page_offset; /* RX entry mod 4096; keep congruent at load. */
  /* Logical frame-home bounds relative to the function's frame base:
   * - frame_size: bytes of negative-offset local frame storage [-frame_size, 0).
   * - neg_span:   bytes of positive-offset incoming/caller-home slots [16, 16 + neg_span).
   * - extra_frame: static scratch frame bytes (varargs, foreign calls, jump tables). */
  int frame_size;
  int neg_span;
  int extra_frame;
  int npins;
  int pin_regs[32];
  uint64_t bc_base;
  uint64_t bc_span;
  uint64_t bc_shadow;
  /* Like AIR_CALL, the reporter takes (address, width) in the target ABI.
   * On e2k this is a guest entry, not a native C function pointer. */
  uint64_t bc_fail_fn;
  /* Optional borrowed output for AIR_TARGET_E2K; NULL disables profiling.
   * See air/e2k.h. No ownership transfer, including when copying the IR. */
  struct AirE2kStats *e2k_stats;
  /* Optional borrowed map for materialized e2k block entries (air/e2k.h). */
  struct AirE2kBlockMap *e2k_blocks;
  /* Bitmask of AIR_E2K_OPT_* backend optimization switches (air/e2k.h). */
  uint32_t e2k_opt_flags;
  /* When non-zero, skip redundant air_valid() checks in hot compile paths.
   * Default 0 keeps full validation. */
  uint8_t skip_verify;
  /* Optional caller-owned PGO inputs (nb entries each; NULL = static heuristic
   * at zero cost). No ownership transfer, including when copying the IR.
   * branch_prob[k] is the Q16 taken probability [0..65535] of block k's exit. */
  const uint32_t *block_counts;
  const uint16_t *branch_prob;
  /* Optional caller-owned shared-CIR hazard certificates, one per block
   * (air/hazard_certificate.h). Lets the pre-RA scheduler drop a
   * conservative memory edge the typed CIR proved unnecessary. No ownership
   * transfer; NULL keeps the existing conservative behavior. */
  const AirCirHazardCertificate *cir_hazard_certs;
  unsigned ncir_hazard_certs;
#if AIR_EXPERIMENTAL_E2K_SSA
  /* Experimental AIR_E2K_SSA_* policy. Never an ownership assertion. */
  uint8_t e2k_ssa_flags;
#endif
#if AIR_EXPERIMENTAL_E2K_UNROLL
  /* 1/3 select strict exact2/exact4, 2/4 use the original bounded group
   * trial. The packed study also has separately encoded hard factors. */
  uint8_t e2k_unroll_factor;
#endif
#if AIR_EXPERIMENTAL_E2K_PACKED
  uint8_t e2k_packed_banks; /* 0/1, 2, 4 scratch banks (each up to four GPRs). */
  uint8_t e2k_packed_bulk; /* Source request: 0/1, 2/4/8/16/32 independent QP. */
  uint8_t e2k_packed_private; /* Internal result of the AOT private-frame proof. */
#endif
  /* Optional borrowed per-function ABI descriptor. Takes precedence over the
   * thread-local air_abi_current_profile() scope; NULL falls back to that
   * scope and then to the target's native descriptor. No ownership transfer,
   * including when copying the IR. */
  const AirAbiProfile *abi_profile;
  /* Resolved optimization requests. Appended to preserve prior field
   * offsets, but AirFunction's public size grows; rebuild consumers and
   * library together. Not serialized, never a hardware capability. */
  AirFeatures features;
  const AirSourceHints *source_hints; /* borrowed; stable old field offsets, rebuild consumers */
  /* Optional CIR-to-AIR provenance metadata arrays (owned by AirFunction;
   * NULL keeps zero-cost legacy path). */
  AirObjFact *obj_facts;
  unsigned nobj_facts, obj_fact_cap;
  AirCallEffect *call_effects; /* parallel to calls[0..ncall_effects) */
  unsigned ncall_effects, call_effect_cap;
  /* Optional borrowed precomputed 256-var interference matrix (uint64_t (*)[4])
   * and Control-Flow Global SSA phi solution (`entry_live[4]` + `phi[nb][4]`)
   * populated by mega-batch coprocessor compilation (`air_compile_batch`). */
  const void *precomputed_interf;
  unsigned precomputed_interf_nv;
  const void *precomputed_ssa;
  unsigned precomputed_ssa_nb;
  unsigned precomputed_ssa_nv;
  /* Unified SSA graph tables directly on AirFunction (NULL when non-SSA):
   * - edge_arg_off[0..nedges] partitions edge_args[0..nedge_args) by physical edge.
   * - block_lines[0..nb) holds optional source line per block (off the 32B AirBlock).
   * - accesses[1..naccesses] holds interned AirMemAccess descriptors.
   * - ssa_mode != 0 marks supplied cross-block SSA (skip VGET/VSET phi placement). */
  uint32_t *edge_arg_off;
  uint32_t *edge_args;
  uint32_t nedges, edge_cap;
  uint32_t nedge_args, edge_arg_cap;
  int *block_lines;
  unsigned block_line_cap;
  AirMemAccess *accesses;
  unsigned naccesses, access_cap;
  uint8_t ssa_mode;
} AirFunction;

static inline int air_block_line(const AirFunction *f, unsigned k) {
  if (!f || !f->block_lines || k >= f->nb || (f->block_line_cap && k >= f->block_line_cap)) return 0;
  return f->block_lines[k];
}

static inline int air_block_set_line(AirFunction *f, unsigned k, int line) {
  if (!f || k >= f->nb) return 0;
  if (!line && !f->block_lines) return 1;
  if (k >= f->block_line_cap) {
    unsigned ncap = f->block_line_cap ? f->block_line_cap : (f->bcap ? f->bcap : f->nb);
    while (ncap <= k) ncap = ncap < (AIR_MAX_BLOCKS / 2u) ? ncap * 2u : AIR_MAX_BLOCKS;
    int *p = (int *)realloc(f->block_lines, (size_t)ncap * sizeof *p);
    if (!p) return 0;
    if (ncap > f->block_line_cap)
      memset(p + f->block_line_cap, 0, (size_t)(ncap - f->block_line_cap) * sizeof *p);
    f->block_lines = p;
    f->block_line_cap = ncap;
  }
  f->block_lines[k] = line;
  return 1;
}

static inline const AirMemAccess *air_val_access(const AirFunction *f, const AirValue *v) {
  if (!f || !v || !v->access_id || !f->accesses || v->access_id > f->naccesses) return NULL;
  return &f->accesses[v->access_id];
}

static inline uint16_t air_intern_access(AirFunction *f, AirMemAccess desc) {
  if (!f) return 0;
  for (unsigned i = 1; i <= f->naccesses; i++) {
    if (memcmp(&f->accesses[i], &desc, sizeof desc) == 0) return (uint16_t)i;
  }
  if (f->naccesses >= 65534u) return 0;
  if (f->naccesses + 1u >= f->access_cap) {
    unsigned ncap = f->access_cap ? f->access_cap * 2u : 16u;
    if (ncap > 65535u) ncap = 65535u;
    AirMemAccess *p = (AirMemAccess *)realloc(f->accesses, (size_t)ncap * sizeof *p);
    if (!p) return 0;
    if (!f->access_cap) memset(p, 0, sizeof *p);
    f->accesses = p;
    f->access_cap = ncap;
  }
  uint16_t id = (uint16_t)(++f->naccesses);
  f->accesses[id] = desc;
  return id;
}

static inline int air_fn_is_ssa(const AirFunction *f) {
  return f && f->ssa_mode != 0;
}

static inline uint32_t air_edge_arg_begin(const AirFunction *f, uint32_t e) {
  if (!f || !f->edge_arg_off || e >= f->nedges) return 0u;
  return f->edge_arg_off[e];
}

static inline uint32_t air_edge_arg_end(const AirFunction *f, uint32_t e) {
  if (!f || !f->edge_arg_off || e >= f->nedges) return 0u;
  return f->edge_arg_off[e + 1u];
}

static inline uint32_t air_edge_arg_count(const AirFunction *f, uint32_t e) {
  if (!f || !f->edge_arg_off || e >= f->nedges) return 0u;
  return f->edge_arg_off[e + 1u] - f->edge_arg_off[e];
}

/* Typed consumers do not infer features from ISA. A zero feature record
 * still carries an explicit policy when marked. Invalid reserved bits are
 * rejected by air_valid(), just as for other descriptor options. */
static inline int air_function_feature_enabled(const AirFunction *f, AirOptFeatureId id) {
  return f && (f->x64_opt_flags & AIR_OPT_FEATURES) && air_features_test(&f->features,id);
}
/* This is deliberately separate from branch_prob: source guesses are not
 * observations and must not veto CFG optimizers. Zero is unknown; otherwise
 * subtract one to recover [0,1000], including both exact endpoints. */
static inline unsigned air_source_taken_hint(const AirFunction *f,unsigned k) {
  if(!air_function_feature_enabled(f,AIR_OPT_FEATURE_SOURCE_HINTS))return 0;
  const AirSourceHints *h=f->source_hints;
  if(!h||!h->edge||h->nb!=f->nb||k>=f->nb||f->block[k].exit!=AIR_JNZ||
     f->block[k].target>=f->nb||
     h->edge[k].target!=f->block[k].target||
     h->edge[k].line!=air_block_line(f,k)||h->edge[k].taken>1001)return 0;
  return h->edge[k].taken;
}
/* Follow empty JMP/NEXT trampolines so source branch hints survive jump
 * threading (air_thread_jumps) without loosening air_source_taken_hint(). */
static inline unsigned air_source_taken_hint_threaded(const AirFunction *f,unsigned k) {
  unsigned direct=air_source_taken_hint(f,k);
  if(direct)return direct;
  if(!air_function_feature_enabled(f,AIR_OPT_FEATURE_SOURCE_HINTS))return 0;
  const AirSourceHints *h=f->source_hints;
  if(!h||!h->edge||h->nb!=f->nb||k>=f->nb||f->block[k].exit!=AIR_JNZ||
     f->block[k].target>=f->nb||h->edge[k].line!=air_block_line(f,k)||
     !h->edge[k].taken||h->edge[k].taken>1001)return 0;
  unsigned cur=h->edge[k].target;
  for(unsigned hop=0;hop<8&&cur<f->nb&&cur!=f->block[k].target;hop++){
    const AirBlock *tb=&f->block[cur];
    if(tb->exit!=AIR_JMP&&tb->exit!=AIR_NEXT)return 0;
    for(unsigned i=tb->start;i<tb->end;i++){
      AirOp op=f->v[i].op;
      if(op!=AIR_NOP&&op!=AIR_IMM)return 0;
    }
    unsigned nxt=tb->exit==AIR_JMP?tb->target:cur+1u;
    if(nxt==cur)return 0;
    cur=nxt;
  }
  return cur==f->block[k].target?h->edge[k].taken:0;
}
/* Migrated feature consumers use a legacy request only for unmarked
 * producers. A marked empty feature set is an explicit veto. */
static inline int air_function_feature_or_legacy(const AirFunction *f, AirOptFeatureId id,
                                                int legacy_requested) {
  return f && (unsigned)id<AIR_OPT_FEATURE_COUNT &&
    ((f->x64_opt_flags & AIR_OPT_FEATURES)
      ? air_function_feature_enabled(f,id) : !!legacy_requested);
}
static inline int air_function_vector_ssa_enabled(const AirFunction *f) {
  return f && air_function_feature_or_legacy(f,AIR_OPT_FEATURE_VECTOR_SSA,
                                           f->x64_opt_flags&AIR_X64_OPT_VECTOR_SSA);
}
static inline int air_function_pair_keep_x_enabled(const AirFunction *f) {
  return f && air_function_feature_or_legacy(f,AIR_OPT_FEATURE_KEEP_X,
                                           f->x64_select&AIR_X64_SELECT_PAIR_KEEP_X);
}
static inline int air_function_pair_tile_enabled(const AirFunction *f) {
  return f && air_function_feature_or_legacy(f,AIR_OPT_FEATURE_STRIPE_TILE,
                                           f->x64_select&AIR_X64_SELECT_PAIR_TILE);
}
static inline void air_function_set_features(AirFunction *f, AirFeatures features) {
  f->features=features;
  f->x64_opt_flags |= AIR_OPT_FEATURES;
}

/* A general/deferred clone clears producer policy. A synchronous trial of
 * the same function restores the marked record, including its typed payload. */
static inline void air_function_restore_trial_features(AirFunction *dst, const AirFunction *src) {
  if (src->x64_opt_flags & AIR_OPT_FEATURES) {
    air_function_set_features(dst,src->features);
    if (air_features_test(&src->features,AIR_OPT_FEATURE_ICACHE_TUNING))
      dst->x64_icache_tuning=src->x64_icache_tuning;
    if (air_features_test(&src->features,AIR_OPT_FEATURE_SOURCE_HINTS))
      dst->source_hints=src->source_hints;
    if (air_features_test(&src->features,AIR_OPT_FEATURE_VOID_RETURN))
      dst->c_void_result=src->c_void_result;
    if (air_features_test(&src->features,AIR_OPT_FEATURE_X64_SCALAR_FP_MEM))
      dst->c_fp_literals=src->c_fp_literals;
  }
}

/* Zero a function descriptor before filling it in. Every optional pointer and
 * scalar is then NULL/zero, which is the documented "not requested" value. */
static inline void air_function_init(AirFunction *f) {
  if (f) *f = (AirFunction){0};
}

/* Inline assembly blobs and pinned physical registers act as opaque scheduling
 * barriers: instruction schedulers cannot track implicit register, flag, or
 * memory dependencies across raw bytes or fixed register pins, so callers must
 * preserve original order whenever nasms or npins is non-zero. */
static inline int air_can_schedule(const AirFunction *f) {
  return f && !f->nasms && !f->npins;
}

static inline uint32_t air_pgo_add_sat(uint32_t acc, uint32_t w) {
  return acc > UINT32_MAX - w ? UINT32_MAX : acc + w;
}

/* Return 1 when block k's branch is strongly biased (> 95% or < 5% taken in
 * Q16 fixed point), indicating hardware branch prediction beats predication. */
static inline int air_pgo_branch_biased(const AirFunction *f, unsigned k) {
  if (!f || !f->branch_prob || k >= f->nb) return 0;
  uint16_t p = f->branch_prob[k];
  return p > 62258u || p < 3277u;
}
