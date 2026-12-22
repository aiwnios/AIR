/* HolyC (c/cir.h / CLFlatNode) adapter onto the shared typed effect-aware
 * Apter CIR (include/air/cir.h).
 *
 * Uses the stable C-contract IC_* / RT_* / ICF_* numeric values shared by
 * c/aiwn_lexparser.h, runtime/core/aiwn_hash.h, and Src/KernelA.HH so standalone AIR
 * builds and tests can exercise HolyC->AirCirArena staging without depending
 * on root c/ headers, while compiler/holyc/backend/block_lower.inc verifies
 * the constants it consumes with _Static_assert. */
#pragma once
#include "air/cir.h"

/* HolyC raw type numbers (runtime/core/aiwn_hash.h). */
enum {
  AIR_CIR_HC_RT_U0    = -1,
  AIR_CIR_HC_RT_UNDEF = 0,
  AIR_CIR_HC_RT_I8i   = 1,
  AIR_CIR_HC_RT_U8i   = 2,
  AIR_CIR_HC_RT_I16i  = 3,
  AIR_CIR_HC_RT_U16i  = 4,
  AIR_CIR_HC_RT_I32i  = 5,
  AIR_CIR_HC_RT_U32i  = 6,
  AIR_CIR_HC_RT_I64i  = 7,
  AIR_CIR_HC_RT_U64i  = 8,
  AIR_CIR_HC_RT_PTR   = 9,
  AIR_CIR_HC_RT_F64   = 10,
  AIR_CIR_HC_RT_FUNC  = 11,
  AIR_CIR_HC_RT_F32   = 12,
};

/* HolyC IC_* opcodes (c/aiwn_lexparser.h). */
enum {
  AIR_CIR_HC_IC_GOTO             = 0,
  AIR_CIR_HC_IC_SQR              = 1,
  AIR_CIR_HC_IC_GOTO_IF          = 2,
  AIR_CIR_HC_IC_TO_I64           = 3,
  AIR_CIR_HC_IC_TO_F64           = 4,
  AIR_CIR_HC_IC_LABEL            = 5,
  AIR_CIR_HC_IC_STATIC           = 6,
  AIR_CIR_HC_IC_LOCAL            = 7,
  AIR_CIR_HC_IC_GLOBAL           = 8,
  AIR_CIR_HC_IC_NOP              = 9,
  AIR_CIR_HC_IC_NEG              = 11,
  AIR_CIR_HC_IC_CHR              = 15,
  AIR_CIR_HC_IC_POW              = 16,
  AIR_CIR_HC_IC_ADD              = 17,
  AIR_CIR_HC_IC_EQ               = 18,
  AIR_CIR_HC_IC_SUB              = 19,
  AIR_CIR_HC_IC_DIV              = 20,
  AIR_CIR_HC_IC_MUL              = 21,
  AIR_CIR_HC_IC_DEREF            = 22,
  AIR_CIR_HC_IC_AND              = 23,
  AIR_CIR_HC_IC_XOR              = 25,
  AIR_CIR_HC_IC_MOD              = 26,
  AIR_CIR_HC_IC_OR               = 27,
  AIR_CIR_HC_IC_LT               = 28,
  AIR_CIR_HC_IC_GT               = 29,
  AIR_CIR_HC_IC_LNOT             = 30,
  AIR_CIR_HC_IC_BNOT             = 31,
  AIR_CIR_HC_IC_EQ_EQ            = 39,
  AIR_CIR_HC_IC_NE               = 40,
  AIR_CIR_HC_IC_LE               = 41,
  AIR_CIR_HC_IC_GE               = 42,
  AIR_CIR_HC_IC_LSH              = 43,
  AIR_CIR_HC_IC_RSH              = 44,
  AIR_CIR_HC_IC_I64              = 57,
  AIR_CIR_HC_IC_F64              = 58,
  AIR_CIR_HC_IC_RET              = 60,
  AIR_CIR_HC_IC_CALL             = 61,
  AIR_CIR_HC_IC_UNBOUNDED_SWITCH = 63,
  AIR_CIR_HC_IC_BOUNDED_SWITCH   = 64,
  AIR_CIR_HC_IC_SUB_RET          = 65,
  AIR_CIR_HC_IC_SUB_PROLOG       = 66,
  AIR_CIR_HC_IC_SUB_CALL         = 67,
  AIR_CIR_HC_IC_TYPECAST         = 68,
  AIR_CIR_HC_IC_BASE_PTR         = 69,
  AIR_CIR_HC_IC_IREG             = 70,
  AIR_CIR_HC_IC_FREG             = 71,
  AIR_CIR_HC_IC_LOAD             = 72,
  AIR_CIR_HC_IC_STORE            = 73,
  AIR_CIR_HC_IC_RELOC            = 77,
  AIR_CIR_HC___IC_CALL           = 78,
  AIR_CIR_HC_IC_SHORT_ADDR       = 82,
  AIR_CIR_HC_IC_BT               = 83,
  AIR_CIR_HC_IC_BTC              = 84,
  AIR_CIR_HC_IC_BTS              = 85,
  AIR_CIR_HC_IC_BTR              = 86,
  AIR_CIR_HC_IC_LBTC             = 87,
  AIR_CIR_HC_IC_LBTS             = 88,
  AIR_CIR_HC_IC_LBTR             = 89,
  AIR_CIR_HC_IC_MAX_I64          = 90,
  AIR_CIR_HC_IC_MIN_I64          = 91,
  AIR_CIR_HC_IC_MAX_U64          = 92,
  AIR_CIR_HC_IC_MIN_U64          = 93,
  AIR_CIR_HC_IC_MAX_F64          = 94,
  AIR_CIR_HC_IC_MIN_F64          = 95,
  AIR_CIR_HC_IC_ABS              = 99,
  AIR_CIR_HC_IC_RAW_BYTES        = 104,
  AIR_CIR_HC_IC_FS               = 107,
  AIR_CIR_HC_IC_GS               = 108,
  AIR_CIR_HC_IC_TO_BOOL          = 109,
  AIR_CIR_HC_IC_SQRT             = 110,
  AIR_CIR_HC_IC_X64_PAUSE        = 0xDD,
  AIR_CIR_HC_IC_F32_PACK_BITS    = 0xDE,
  AIR_CIR_HC_IC_F32_UNPACK_BITS  = 0xDF,
};

enum {
  AIR_CIR_HC_ICF_LOCK_EXPR = 128,
};

/* Scalar projection of a HolyC CIRNode / CLFlatNode. */
typedef struct {
  int32_t idx;
  int32_t op;
  int32_t raw;
  int32_t flags;
  int32_t length;
  int32_t line;
  uint64_t integer;
  /* Multi-way switch payload (IC_BOUNDED_SWITCH / IC_UNBOUNDED_SWITCH).
   * Block ids are the producer's block numbers, as in AirCirSwitchCase. */
  const AirCirSwitchCase *switch_cases;
  uint32_t switch_count;
  uint32_t switch_fallback;
  /* Call payload (IC_CALL / __IC_CALL). arg values are shared node ids. */
  const char *call_sym;
  const uint32_t *call_args;
  const AirCirType *call_arg_types;
  uint32_t call_nargs;
  uint32_t call_nfixed;
  uint16_t call_flags;
} AirCirHolycNodeDesc;

static inline AirCirOp air_cir_holyc_op_to_shared(int32_t ic_op, int32_t ic_flags,
                                                  uint8_t *mem_order_out) {
  uint8_t ord = (ic_flags & AIR_CIR_HC_ICF_LOCK_EXPR)
                    ? AIR_CIR_ORD_SEQ_CST : AIR_CIR_ORD_NONE;
  AirCirOp out = AIR_CIR_OP_NOP;
  switch (ic_op) {
  case AIR_CIR_HC_IC_ADD:              out = AIR_CIR_OP_ADD; break;
  case AIR_CIR_HC_IC_SUB:              out = AIR_CIR_OP_SUB; break;
  case AIR_CIR_HC_IC_MUL:              out = AIR_CIR_OP_MUL; break;
  case AIR_CIR_HC_IC_DIV:              out = AIR_CIR_OP_DIV; break;
  case AIR_CIR_HC_IC_MOD:              out = AIR_CIR_OP_MOD; break;
  case AIR_CIR_HC_IC_LSH:              out = AIR_CIR_OP_SHL; break;
  case AIR_CIR_HC_IC_RSH:              out = AIR_CIR_OP_SHR; break;
  case AIR_CIR_HC_IC_AND:              out = AIR_CIR_OP_AND; break;
  case AIR_CIR_HC_IC_OR:               out = AIR_CIR_OP_OR; break;
  case AIR_CIR_HC_IC_XOR:              out = AIR_CIR_OP_XOR; break;
  case AIR_CIR_HC_IC_NEG:              out = AIR_CIR_OP_NEG; break;
  case AIR_CIR_HC_IC_BNOT:             out = AIR_CIR_OP_BNOT; break;
  case AIR_CIR_HC_IC_LNOT:             out = AIR_CIR_OP_LNOT; break;
  case AIR_CIR_HC_IC_TO_BOOL:          out = AIR_CIR_OP_TO_BOOL; break;
  case AIR_CIR_HC_IC_EQ_EQ:            out = AIR_CIR_OP_EQ; break;
  case AIR_CIR_HC_IC_NE:               out = AIR_CIR_OP_NE; break;
  case AIR_CIR_HC_IC_LT:               out = AIR_CIR_OP_LT; break;
  case AIR_CIR_HC_IC_LE:               out = AIR_CIR_OP_LE; break;
  case AIR_CIR_HC_IC_GT:               out = AIR_CIR_OP_GT; break;
  case AIR_CIR_HC_IC_GE:               out = AIR_CIR_OP_GE; break;
  case AIR_CIR_HC_IC_LOAD:
  case AIR_CIR_HC_IC_DEREF:            out = AIR_CIR_OP_LOAD; break;
  case AIR_CIR_HC_IC_STORE:
  case AIR_CIR_HC_IC_EQ:               out = AIR_CIR_OP_STORE; break;
  case AIR_CIR_HC_IC_I64:
  case AIR_CIR_HC_IC_CHR:              out = AIR_CIR_OP_CONST; break;
  case AIR_CIR_HC_IC_F64:              out = AIR_CIR_OP_FCONST; break;
  case AIR_CIR_HC_IC_BASE_PTR:
  case AIR_CIR_HC_IC_LOCAL:            out = AIR_CIR_OP_LOCAL; break;
  case AIR_CIR_HC_IC_GLOBAL:
  case AIR_CIR_HC_IC_STATIC:
  case AIR_CIR_HC_IC_RELOC:
  case AIR_CIR_HC_IC_SHORT_ADDR:       out = AIR_CIR_OP_SYMBOL; break;
  case AIR_CIR_HC_IC_IREG:
  case AIR_CIR_HC_IC_FREG:             out = AIR_CIR_OP_REG_GET; break;
  case AIR_CIR_HC_IC_CALL:
  case AIR_CIR_HC___IC_CALL:           out = AIR_CIR_OP_CALL; break;
  case AIR_CIR_HC_IC_GOTO:             out = AIR_CIR_OP_JUMP; break;
  case AIR_CIR_HC_IC_GOTO_IF:          out = AIR_CIR_OP_BRANCH; break;
  case AIR_CIR_HC_IC_RET:              out = AIR_CIR_OP_RETURN; break;
  case AIR_CIR_HC_IC_BOUNDED_SWITCH:
  case AIR_CIR_HC_IC_UNBOUNDED_SWITCH: out = AIR_CIR_OP_SWITCH; break;
  case AIR_CIR_HC_IC_TO_I64:
  case AIR_CIR_HC_IC_TO_F64:
  case AIR_CIR_HC_IC_TYPECAST:         out = AIR_CIR_OP_CAST; break;
  case AIR_CIR_HC_IC_BT:               out = AIR_CIR_OP_BIT_TEST; break;
  case AIR_CIR_HC_IC_BTS:              out = AIR_CIR_OP_BIT_TEST_SET; break;
  case AIR_CIR_HC_IC_BTR:              out = AIR_CIR_OP_BIT_TEST_RESET; break;
  case AIR_CIR_HC_IC_BTC:              out = AIR_CIR_OP_BIT_TEST_COMPLEMENT; break;
  case AIR_CIR_HC_IC_LBTS:
    out = AIR_CIR_OP_BIT_TEST_SET; ord = AIR_CIR_ORD_SEQ_CST; break;
  case AIR_CIR_HC_IC_LBTR:
    out = AIR_CIR_OP_BIT_TEST_RESET; ord = AIR_CIR_ORD_SEQ_CST; break;
  case AIR_CIR_HC_IC_LBTC:
    out = AIR_CIR_OP_BIT_TEST_COMPLEMENT; ord = AIR_CIR_ORD_SEQ_CST; break;
  case AIR_CIR_HC_IC_FS:
  case AIR_CIR_HC_IC_GS:               out = AIR_CIR_OP_SEG_BASE; break;
  case AIR_CIR_HC_IC_X64_PAUSE:        out = AIR_CIR_OP_X64_PAUSE; break;
  case AIR_CIR_HC_IC_RAW_BYTES:        out = AIR_CIR_OP_RAW_BYTES; break;
  case AIR_CIR_HC_IC_MIN_I64:
  case AIR_CIR_HC_IC_MIN_U64:
  case AIR_CIR_HC_IC_MIN_F64:          out = AIR_CIR_OP_MIN; break;
  case AIR_CIR_HC_IC_MAX_I64:
  case AIR_CIR_HC_IC_MAX_U64:
  case AIR_CIR_HC_IC_MAX_F64:          out = AIR_CIR_OP_MAX; break;
  case AIR_CIR_HC_IC_ABS:              out = AIR_CIR_OP_ABS; break;
  case AIR_CIR_HC_IC_SQRT:             out = AIR_CIR_OP_SQRT; break;
  case AIR_CIR_HC_IC_SQR:              out = AIR_CIR_OP_SQR; break;
  case AIR_CIR_HC_IC_POW:              out = AIR_CIR_OP_POW; break;
  case AIR_CIR_HC_IC_SUB_CALL:         out = AIR_CIR_OP_SUB_CALL; break;
  case AIR_CIR_HC_IC_SUB_PROLOG:       out = AIR_CIR_OP_SUB_PROLOG; break;
  case AIR_CIR_HC_IC_SUB_RET:          out = AIR_CIR_OP_SUB_RET; break;
  case AIR_CIR_HC_IC_F32_PACK_BITS:    out = AIR_CIR_OP_F32_PACK_BITS; break;
  case AIR_CIR_HC_IC_F32_UNPACK_BITS:  out = AIR_CIR_OP_F32_UNPACK_BITS; break;
  default:                             out = AIR_CIR_OP_NOP; break;
  }
  if (mem_order_out)
    *mem_order_out = ord;
  return out;
}

/* Stage one HolyC CIR node into the shared typed effect-aware AirCirArena. */
static inline AirCirNode *air_cir_stage_holyc_node(
    AirCirArena *a, uint32_t block_id, AirCirHolycNodeDesc d,
    int32_t lhs_node, int32_t rhs_node, uint32_t home_id) {
  uint8_t ord = AIR_CIR_ORD_NONE;
  AirCirOp op = air_cir_holyc_op_to_shared(d.op, d.flags, &ord);
  if (op == AIR_CIR_OP_NOP)
    return NULL;
  AirCirType ty = air_cir_type_from_holyc_raw(d.raw);
  if (op == AIR_CIR_OP_SEG_BASE)
    ty.flags |= (d.op == AIR_CIR_HC_IC_GS) ? AIR_CIR_TF_SEG_GS : AIR_CIR_TF_SEG_FS;
  if (ord == AIR_CIR_ORD_SEQ_CST && (op == AIR_CIR_OP_LOAD || op == AIR_CIR_OP_STORE))
    ty.flags |= AIR_CIR_TF_ATOMIC;

  AirCirType vt = (op == AIR_CIR_OP_STORE) ? air_cir_type_void() : ty;
  AirCirNode *n = air_cir_new(a, op, vt);
  if (!n)
    return NULL;
  n->dialect = AIR_CIR_DIALECT_HOLYC;
  n->block = block_id;
  n->a = lhs_node;
  n->b = rhs_node;
  n->storage_type = ty;
  n->mem_order = ord;
  n->home_id = home_id;
  n->source_id = (uint32_t)(d.idx > 0 ? d.idx : 0);
  n->line = (uint32_t)(d.line > 0 ? d.line : 0);
  n->imm = d.integer;
  /* Variable-arity side tables must exist before emit() recomputes effects. */
  if (op == AIR_CIR_OP_SWITCH) {
    uint32_t sw = air_cir_switch_add(a, d.switch_fallback, d.switch_cases,
                                    d.switch_count);
    if (!sw)
      return NULL;
    n->aux_index = sw;
    n->imm = d.switch_count;
  } else if (op == AIR_CIR_OP_CALL) {
    n->node_flags = d.call_flags;
    uint32_t ci = air_cir_call_add(a, (AirCirCallDesc){
        .nargs = d.call_nargs,
        .nfixed = d.call_nfixed,
        .flags = d.call_flags,
        .callee_sym = d.call_sym,
      }, d.call_args, d.call_arg_types);
    if (!ci)
      return NULL;
    n->aux_index = ci;
  }
  air_cir_emit(a, n);
  return n;
}
