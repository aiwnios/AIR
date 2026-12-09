/* Typed block IR. Scalar SSA values are local to a block. Explicit virtual
 * variables carry mutable state across blocks. */
#pragma once
#include <stdint.h>
#include <stddef.h>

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
  AIR_BOOL = 3
} AirType;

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

typedef enum {
  AIR_NOP = 0,
  AIR_ARG,          /* imm = param index (0..argc-1), type = I64/U64/F64 */
  AIR_IMM,          /* imm = 64-bit constant (int or IEEE-754 f64 bits) */
  AIR_COPY,         /* a */
  AIR_VGET,         /* imm = var id */
  AIR_VSET,         /* imm = var id, a = value */
  AIR_FRAME_ADDR,   /* imm = signed byte offset from the logical frame base */
  AIR_PIN_GET,      /* aux = physical GPR index */
  AIR_PIN_SET,      /* aux = physical GPR index, a = value */
  AIR_PIN_ADDR,     /* aux = pin table index (0..npins-1) */
  AIR_DATA_ADDR,    /* aux = data_idx, imm = extra byte offset */
  AIR_SHORT_ADDR,   /* aux = data_idx (short relocation) */
  AIR_LADDR,        /* aux = target block index */
  /* Integer unary & binary */
  AIR_ZERO,         /* !a -> 0/1 */
  AIR_NEG,          /* -a */
  AIR_BNOT,         /* ~a */
  AIR_SEXT,         /* a, aux = source width (1, 2, 4) */
  AIR_ZEXT,         /* a, aux = source width (1, 2, 4) */
  AIR_ADD,
  AIR_SUB,
  AIR_MUL,
  AIR_UMULHI,       /* high 64 bits of a full unsigned product */
  AIR_SDIV,
  AIR_UDIV,
  AIR_SMOD,
  AIR_UMOD,
  AIR_AND,
  AIR_OR,
  AIR_XOR,
  AIR_SHL,
  AIR_SHR,          /* logical (unsigned) right shift */
  AIR_SAR,          /* arithmetic (signed) right shift */
  AIR_ICMP,         /* a, b, aux = AirCc */
  AIR_SELECT,       /* a = cond, b = true_val, c = false_val */
  /* Floating-point (F64) */
  AIR_FADD,
  AIR_FSUB,
  AIR_FMUL,
  AIR_FDIV,
  AIR_FNEG,
  AIR_FABS,
  AIR_FSQRT,
  AIR_FCMP,         /* a, b, aux = AirCc (EQ, NE, SLT, SLE, SGT, SGE) */
  AIR_I2F,          /* signed i64 -> f64 */
  AIR_U2F,          /* unsigned u64 -> f64 */
  AIR_F2I,          /* f64 -> signed i64 (saturating, NaN -> 0) */
  AIR_F2U,          /* f64 -> unsigned u64 (saturating, NaN/neg -> 0) */
  AIR_BITCAST_I2F,  /* i64 bits -> f64 */
  AIR_BITCAST_F2I,  /* f64 -> i64 bits */
  /* Memory, segments, atomics, builtins */
  AIR_LOAD,         /* a = addr, aux = width | (is_signed << 4) | (is_f64 << 5) */
  AIR_STORE,        /* a = addr, b = val, aux = width | (is_f64 << 5) */
  AIR_SEG_LOAD,     /* imm = segment offset, aux = is_gs */
  AIR_ATOMIC_RMW,   /* a = addr, b = val, aux = width | (rmw_op << 4) | (is_signed << 8) */
  AIR_BITOP,        /* a = addr, b = bit, aux = (op << 1) | lock */
  AIR_MEMCPY_SMALL, /* a = dst, b = src, imm = size (1..128) */
  AIR_MEMSET_SMALL, /* a = dst, aux = byte (0..255), imm = size (1..128) */
  AIR_MEMCMP_SMALL, /* a = lhs, b = rhs, imm = size (1..128) -> 0/1 */
  AIR_BOUNDS_CHECK, /* a = addr, aux = width */
  /* Calls & inline raw asm */
  AIR_CALL,         /* aux = call_id, a = callee (if !is_short) */
  AIR_RAW_ASM       /* aux = asm_id */
} AirOp;

typedef enum {
  AIR_NEXT = 0,
  AIR_RET = 1,
  AIR_JMP = 2,
  AIR_JNZ = 3,
  AIR_JMPI = 4,
  AIR_TRAP = 5
} AirExit;

typedef struct {
  AirOp op;
  AirType type;
  unsigned a, b, c;
  int aux;
  uint64_t imm;
  int line;
} AirValue;

typedef struct {
  unsigned start, end, result, target;
  AirExit exit;
  int line;
} AirBlock;

typedef struct {
  AirType type;
  unsigned uses;
} AirVar;

typedef struct {
  unsigned val;
  uint8_t is_f64;
} AirCallArg;

typedef struct {
  unsigned arg_start;
  unsigned nargs;
  uint8_t ret_f64;
  uint8_t is_vararg;
  uint8_t is_short;
  uint8_t has_vargc_val;
  uint8_t frame_read_only;  /* Frontend guarantees no writes to private frame slots. */
  int short_data_idx;
  int vargc_imm;
  unsigned vargc_val;
} AirCall;

typedef struct {
  const uint8_t *bytes;
  unsigned len;
  unsigned reloc_start;
  unsigned nrelocs;
  unsigned emit_off;
} AirRawAsm;

typedef struct {
  AirValue *v;
  unsigned nv, vcap;
  AirBlock *block;
  unsigned nb, bcap;
  AirVar *vars;
  unsigned nvars, varcap;
  AirCall *calls;
  unsigned ncalls, callcap;
  AirCallArg *call_args;
  unsigned ncall_args, call_argcap;
  AirRawAsm *asms;
  unsigned nasms, asmcap;
  uint8_t *param_f64;
  unsigned argc, param_cap;
  int ret_f64;
  int is_vararg;
  int is_aot;
  int use_avx;
  uint8_t use_cfg_analysis;  /* Enable bounded CFG refinement in RISC layout. */
  int frame_size;   /* size of frame locals at negative offsets */
  int neg_span;     /* extent of positive logical frame offsets */
  int extra_frame;  /* static scratch frame bytes (varargs, foreign calls, jump tables) */
  int npins;
  int pin_regs[32];
  uint64_t bc_base;
  uint64_t bc_span;
  uint64_t bc_shadow;
  uint64_t bc_fail_fn;
} AirFunction;
