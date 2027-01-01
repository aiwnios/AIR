/* C23 producer/consumer bridge onto the shared typed effect-aware Apter CIR
 * (include/air/cir.h).
 *
 * Stages every C23 function into an AirCirArena (preserving value/storage
 * types, private local homes, volatile/atomic/segment qualifiers, and exact
 * C23 opcodes) and lowers C23 integer/pointer scalar arithmetic, shifts,
 * comparisons, and scalar loads/stores through the shared air_cir_lower_node()
 * consumer with byte-identical AIR output. */
#include "air/cir_frame_address.h"

static AirCirType cir_type_to_shared(CirType t) {
  uint8_t kind = AIR_CIR_TY_VOID;
  switch ((CirKind)t.kind) {
  case CIR_VOID:  kind = AIR_CIR_TY_VOID; break;
  case CIR_INT:   kind = AIR_CIR_TY_INT; break;
  case CIR_FLOAT: kind = AIR_CIR_TY_FLOAT; break;
  case CIR_PTR:   kind = AIR_CIR_TY_PTR; break;
  case CIR_AGG:   kind = AIR_CIR_TY_AGG; break;
  }
  /* The frontend and shared arena use the same seven storage qualifier
     bits. Bit 7 is different (BF16 vs restrict) and must not cross over. */
  _Static_assert((int)CIR_UNSIGNED == (int)AIR_CIR_TF_UNSIGNED &&
                 (int)CIR_VOLATILE == (int)AIR_CIR_TF_VOLATILE &&
                 (int)CIR_ATOMIC == (int)AIR_CIR_TF_ATOMIC &&
                 (int)CIR_BOOL == (int)AIR_CIR_TF_BOOL &&
                 (int)CIR_BY_MEMORY == (int)AIR_CIR_TF_BY_MEMORY &&
                 (int)CIR_SEG_FS == (int)AIR_CIR_TF_SEG_FS &&
                 (int)CIR_SEG_GS == (int)AIR_CIR_TF_SEG_GS, "CIR flag mapping");
  uint8_t flags = t.flags & (CIR_UNSIGNED | CIR_VOLATILE | CIR_ATOMIC | CIR_BOOL |
                             CIR_BY_MEMORY | CIR_SEG_FS | CIR_SEG_GS);
  uint8_t as = (t.flags & CIR_SEG_GS) ? AIR_CIR_AS_GS
             : (t.flags & CIR_SEG_FS) ? AIR_CIR_AS_FS : AIR_CIR_AS_FLAT;
  return (AirCirType){
    .kind = kind,
    .flags = flags,
    .abi = t.abi,
    .addr_space = as,
    .bits = t.bits,
    .size = t.size,
    .align = t.align,
  };
}

static AirCirOp cir_op_to_shared(uint8_t op) {
  switch ((CirOp)op) {
  case CIR_PARAM:            return AIR_CIR_OP_PARAM;
  case CIR_CONST:            return AIR_CIR_OP_CONST;
  case CIR_FCONST:           return AIR_CIR_OP_FCONST;
  case CIR_LOCAL:            return AIR_CIR_OP_LOCAL;
  case CIR_SYMBOL:           return AIR_CIR_OP_SYMBOL;
  case CIR_LOAD:             return AIR_CIR_OP_LOAD;
  case CIR_STORE:            return AIR_CIR_OP_STORE;
  case CIR_COPY:             return AIR_CIR_OP_COPY;
  case CIR_CAST:             return AIR_CIR_OP_CAST;
  case CIR_ADD:              return AIR_CIR_OP_ADD;
  case CIR_SUB:              return AIR_CIR_OP_SUB;
  case CIR_MUL:              return AIR_CIR_OP_MUL;
  case CIR_DIV:              return AIR_CIR_OP_DIV;
  case CIR_MOD:              return AIR_CIR_OP_MOD;
  case CIR_SHL:              return AIR_CIR_OP_SHL;
  case CIR_SHR:              return AIR_CIR_OP_SHR;
  case CIR_AND:              return AIR_CIR_OP_AND;
  case CIR_OR:               return AIR_CIR_OP_OR;
  case CIR_XOR:              return AIR_CIR_OP_XOR;
  case CIR_NEG:              return AIR_CIR_OP_NEG;
  case CIR_BNOT:             return AIR_CIR_OP_BNOT;
  case CIR_EQ:               return AIR_CIR_OP_EQ;
  case CIR_NE:               return AIR_CIR_OP_NE;
  case CIR_LT:               return AIR_CIR_OP_LT;
  case CIR_LE:               return AIR_CIR_OP_LE;
  case CIR_GT:               return AIR_CIR_OP_GT;
  case CIR_GE:               return AIR_CIR_OP_GE;
  case CIR_PTRADD:           return AIR_CIR_OP_PTRADD;
  case CIR_CALL:             return AIR_CIR_OP_CALL;
  case CIR_JUMP:             return AIR_CIR_OP_JUMP;
  case CIR_BRANCH:           return AIR_CIR_OP_BRANCH;
  case CIR_RETURN:           return AIR_CIR_OP_RETURN;
  case CIR_SOURCE_UNREACHABLE: /* proof sees original typed C terminator */
  case CIR_UNREACHABLE:      return AIR_CIR_OP_UNREACHABLE;
  case CIR_ASM:              return AIR_CIR_OP_ASM;
  case CIR_BIT_INTRINSIC:    return AIR_CIR_OP_BIT_INTRINSIC;
  case CIR_VA_START:         return AIR_CIR_OP_VA_START;
  case CIR_VA_COPY:          return AIR_CIR_OP_VA_COPY;
  case CIR_VA_END:           return AIR_CIR_OP_VA_END;
  case CIR_VA_ARG:           return AIR_CIR_OP_VA_ARG;
  case CIR_STACK_SAVE:       return AIR_CIR_OP_STACK_SAVE;
  case CIR_STACK_RESTORE:    return AIR_CIR_OP_STACK_RESTORE;
  case CIR_VLA_ALLOC:        return AIR_CIR_OP_VLA_ALLOC;
  case CIR_ATOMIC_OP:        return AIR_CIR_OP_ATOMIC_OP;
  case CIR_TLS_ADDR:         return AIR_CIR_OP_TLS_ADDR;
  case CIR_OVERFLOW:         return AIR_CIR_OP_OVERFLOW;
  case CIR_LABEL_MARK:       return AIR_CIR_OP_LABEL_MARK;
  case CIR_LABEL_ADDR:       return AIR_CIR_OP_LABEL_ADDR;
  case CIR_INDIRECT_JUMP:    return AIR_CIR_OP_INDIRECT_JUMP;
  case CIR_FRAME_ADDRESS:    return AIR_CIR_OP_FRAME_ADDRESS;
  case CIR_RETURN_ADDRESS:   return AIR_CIR_OP_RETURN_ADDRESS;
  case CIR_ALLOCA:           return AIR_CIR_OP_ALLOCA;
  case CIR_SWITCH:           return AIR_CIR_OP_SWITCH;
  case CIR_VECTOR_CMP:       return AIR_CIR_OP_VECTOR_CMP;
  case CIR_VECTOR_MOVEMASK:  return AIR_CIR_OP_VECTOR_MOVEMASK;
  case CIR_VECTOR_SHR_BYTES: return AIR_CIR_OP_VECTOR_SHR_BYTES;
  case CIR_X64_CRC32:        return AIR_CIR_OP_X64_CRC32;
  case CIR_GNU_SETJMP:       return AIR_CIR_OP_GNU_SETJMP;
  case CIR_GNU_LONGJMP:      return AIR_CIR_OP_GNU_LONGJMP;
  case CIR_VECTOR_BITWISE:   return AIR_CIR_OP_VECTOR_BITWISE;
  case CIR_X64_BMI:          return AIR_CIR_OP_X64_BMI;
  case CIR_VECTOR_MOVNTDQ:   return AIR_CIR_OP_VECTOR_MOVNTDQ;
  case CIR_X64_PAUSE:        return AIR_CIR_OP_X64_PAUSE;
  case CIR_PREFETCH:         return AIR_CIR_OP_PREFETCH;
  case CIR_VECTOR_LANE:      return AIR_CIR_OP_VECTOR_LANE;
  case CIR_VECTOR_SPLAT:     return AIR_CIR_OP_VECTOR_SPLAT;
  case CIR_VECTOR_MEM:       return AIR_CIR_OP_VECTOR_MEM;
  case CIR_VECTOR_BLENDV:    return AIR_CIR_OP_VECTOR_BLENDV;
  }
  return AIR_CIR_OP_NOP;
}

static uint8_t cir_atomic_to_shared(uint64_t sub) {
  switch ((CirAtomic)sub) {
  case C_ATOMIC_LOAD:         return AIR_CIR_ATOMIC_LOAD;
  case C_ATOMIC_EXCHANGE:     return AIR_CIR_ATOMIC_EXCHANGE;
  case C_ATOMIC_COMPARE:      return AIR_CIR_ATOMIC_COMPARE;
  case C_ATOMIC_ADD:          return AIR_CIR_ATOMIC_ADD;
  case C_ATOMIC_SUB:          return AIR_CIR_ATOMIC_SUB;
  case C_ATOMIC_AND:          return AIR_CIR_ATOMIC_AND;
  case C_ATOMIC_OR:           return AIR_CIR_ATOMIC_OR;
  case C_ATOMIC_XOR:          return AIR_CIR_ATOMIC_XOR;
  case C_ATOMIC_THREAD_FENCE: return AIR_CIR_ATOMIC_THREAD_FENCE;
  case C_ATOMIC_SIGNAL_FENCE: return AIR_CIR_ATOMIC_SIGNAL_FENCE;
  }
  return AIR_CIR_ATOMIC_EXCHANGE;
}

static uint16_t cir_call_flags_to_shared(uint8_t cf) {
  uint16_t out = AIR_CIR_CALL_NONE;
  if (cf & CIR_CALL_RETURNS_TWICE)  out |= AIR_CIR_CALL_RETURNS_TWICE;
  if (cf & CIR_CALL_VARIADIC)       out |= AIR_CIR_CALL_VARIADIC;
  if (cf & CIR_CALL_MS_ABI)         out |= AIR_CIR_CALL_MS_ABI;
  if (cf & CIR_CALL_PRIVATE_DIRECT) out |= AIR_CIR_CALL_PRIVATE_DIRECT;
  if (cf & CIR_CALL_LTO_CANDIDATE)  out |= AIR_CIR_CALL_LTO_CANDIDATE;
  if (cf & CIR_CALL_NO_PROTOTYPE)   out |= AIR_CIR_CALL_NO_PROTOTYPE;
  return out;
}

/* The x86-64 lowering only consults the staged node for the scalar Apter
   operations and for calls (multi-way terminators lower from the shared
   switch table when staging captured one). Materializing every other node
   costs a full second copy of the function for nothing, so x86-64 stages on
   demand; other targets keep full staging because their hazard certificate
   is built from the complete arena. */
static bool shared_node_used(CirOp op) {
  switch (op) {
  case CIR_CALL: case CIR_SWITCH:
  case CIR_LOAD: case CIR_STORE: case CIR_ADD: case CIR_PTRADD:
  case CIR_SUB: case CIR_MUL: case CIR_DIV: case CIR_MOD: case CIR_SHL:
  case CIR_SHR: case CIR_AND: case CIR_OR: case CIR_XOR: case CIR_NEG:
  case CIR_BNOT: case CIR_EQ: case CIR_NE: case CIR_LT: case CIR_LE:
  case CIR_GT: case CIR_GE:
    return true;
  default:
    return false;
  }
}

/* Copy the node-local CIR facts the shared lowering reads. */
static void shared_node_fill(Fn *s, AirCirNode *n, const CirInst *i, uint32_t bid) {
  AirCirArena *a = s->shared_cir;
  n->block = bid;
  n->source_id = i->id;
  n->line = i->loc.line;
  /* air_cir_new initialized both value_type and storage_type from i->type. */
  n->sym = cir_symbol(i);
  if (i->op == CIR_LOCAL) {
    AirCirStorageHome home = {
      .kind = AIR_CIR_HOME_LOCAL_FRAME,
      .is_private = (uint8_t)(i->id && s->values[i->id].private_bytes != 0),
      .storage_type = (AirCirType){
        .kind = AIR_CIR_TY_AGG,
        .size = (uint32_t)i->imm,
        .align = (uint32_t)i->hi,
      },
      .source_id = i->id,
    };
    /* Preserve the scalar storage type and stable home ID for shared
     * consumers even when the native path emits no frame address. */
    if(i->id && s->values[i->id].block_value){
      home.kind=AIR_CIR_HOME_BLOCK_VALUE;
      home.storage_type=cir_type_to_shared(s->values[i->id].type);
      home.storage_type.align=(uint32_t)i->hi;
    }
    uint32_t hid = air_cir_home_add(a, home);
    n->home_id = hid;
    n->imm = i->imm;
    n->imm_hi = i->hi;
    if (i->id)
      s->values[i->id].shared_home = hid;
  } else if (i->op == CIR_ADD && i->subop == CIR_ADD_GUARDED_U32_NUW) {
    n->node_flags = AIR_CIR_ARITH_NUW;
  } else if (i->op == CIR_LOAD || i->op == CIR_STORE) {
    if (i->type.flags & CIR_ATOMIC)
      n->mem_order = AIR_CIR_ORD_SEQ_CST;
    else if (i->type.flags & CIR_VOLATILE)
      n->mem_order = AIR_CIR_ORD_VOLATILE;
  } else if (i->op == CIR_ATOMIC_OP) {
    n->subop = cir_atomic_to_shared(i->imm);
    n->mem_order = (i->imm == C_ATOMIC_SIGNAL_FENCE)
        ? AIR_CIR_ORD_SIGNAL_FENCE : AIR_CIR_ORD_SEQ_CST;
  } else if (i->op == CIR_JUMP || i->op == CIR_BRANCH || i->op == CIR_LABEL_ADDR) {
    n->imm = i->yes;
    n->imm_hi = i->no;
  } else if (i->op == CIR_ASM && i->asm_data) {
    bool clob_mem = false, clob_cc = false;
    for (size_t cl = 0; cl < i->asm_data->clobbers.len; ++cl) {
      if (!strcmp(i->asm_data->clobbers.data[cl], "memory"))
        clob_mem = true;
      else if (!strcmp(i->asm_data->clobbers.data[cl], "cc"))
        clob_cc = true;
    }
    n->aux_index = air_cir_asm_add(a, (AirCirAsmDesc){
      .text = i->asm_data->text,
      .clobber_gpr_mask = AIR_CIR_REG_MASK_ALL,
      .clobber_fpr_mask = UINT32_MAX,
      .is_volatile = (uint8_t)i->asm_data->is_volatile,
      .is_extended = (uint8_t)i->asm_data->extended,
      .clobbers_memory = (uint8_t)(clob_mem || !i->asm_data->extended),
      .clobbers_flags = (uint8_t)(clob_cc || !i->asm_data->extended),
      .serial = i->asm_data->serial,
    });
  } else if (i->op == CIR_CALL) {
    n->node_flags = cir_call_flags_to_shared(i->call_flags);
  } else if (i->op == CIR_CONST || i->op == CIR_FCONST || i->op == CIR_PARAM ||
             i->op == CIR_VLA_ALLOC || i->op == CIR_BIT_INTRINSIC ||
             i->op == CIR_FRAME_ADDRESS || i->op == CIR_RETURN_ADDRESS ||
             i->op == CIR_VECTOR_CMP || i->op == CIR_VECTOR_MOVEMASK || i->op == CIR_VECTOR_SHR_BYTES ||
             i->op == CIR_VECTOR_BITWISE || i->op == CIR_X64_CRC32 ||
             i->op == CIR_X64_BMI || i->op == CIR_PREFETCH ||
             i->op == CIR_VECTOR_LANE || i->op == CIR_VECTOR_SPLAT ||
             i->op == CIR_VECTOR_MEM) {
    n->imm = i->imm;
    n->imm_hi = i->hi;
  }
}

/* Call and switch side tables that staging pass 2 used to link. */
static void shared_node_tables(Fn *s, AirCirNode *n, const CirInst *i) {
  AirCirArena *a = s->shared_cir;
  if ((i->op == CIR_LOAD || i->op == CIR_STORE) && i->a && s->values[i->a].shared_home) {
    Value *home = &s->values[i->a];
    n->home_id = home->shared_home;
    if (home->block_value) {
      if (i->op == CIR_STORE) home->block_def_node = n->b;
      else n->c = home->block_def_node;
    }
  }
  if (i->op == CIR_CALL) {
    size_t nargs = cir_nargs(i);
    const CirId *cargs = cir_args(i);
    const CirType *ctypes = cir_arg_types(i);
    uint32_t args_buf[16];
    AirCirType types_buf[16];
    uint32_t *args = nargs > 16 ? malloc(nargs * sizeof(*args)) : args_buf;
    AirCirType *types = nargs > 16 ? malloc(nargs * sizeof(*types)) : types_buf;
    if (!args || !types) {
      if (nargs > 16) { free(args); free(types); }
      fe_error(i->loc, "out of memory staging shared CIR call arguments");
    }
    for (size_t u = 0; u < nargs; ++u) {
      args[u] = cargs[u] ? (uint32_t)s->values[cargs[u]].shared_node : 0u;
      types[u] = cir_type_to_shared(ctypes ? ctypes[u] : s->values[cargs[u]].type);
    }
    n->aux_index = air_cir_call_add(a, (AirCirCallDesc){
      .nargs = (uint32_t)nargs,
      .nfixed = (uint32_t)cir_nfixed(i),
      .flags = n->node_flags,
      .lto_sig = (uint16_t)(i->subop | ((uint16_t)i->lto_sig_hi << 8)),
      .callee_sym = i->sym,
    }, args, types);
    if (nargs > 16) {
      free(args);
      free(types);
    }
  }
  if (i->op == CIR_SWITCH && i->dispatch) {
    const CirSwitch *d = i->dispatch;
    AirCirSwitchCase *cases = NULL;
    if (d->count) {
      cases = malloc(d->count * sizeof(*cases));
      if (!cases)
        fe_error(i->loc, "out of memory staging shared CIR switch");
      for (size_t u = 0; u < d->count; ++u)
        cases[u] = (AirCirSwitchCase){
          .key = d->cases[u].key,
          .span = d->cases[u].span,
          .target_block = (uint32_t)d->cases[u].target,
        };
    }
    uint32_t sw = air_cir_switch_add(a, (uint32_t)d->fallback, cases,
                                    (uint32_t)d->count);
    free(cases);
    if (!sw)
      fe_error(i->loc, "out of memory staging shared CIR switch");
    n->aux_index = sw;
    n->imm = d->count;
  }
}

/* Materialize one instruction's shared node on first use. Returns NULL when
   no shared lowering consumer reads this instruction. */
static AirCirNode *shared_node_at(Fn *s, const CirInst *i, size_t flat, uint32_t bid) {
  AirCirArena *a = s->shared_cir;
  if (!a) return NULL;
  const bool lazy = s->target == CIR_TARGET_X86_64;
  if (lazy) {
    /* translate() visits each instruction once in increasing flat position;
       a SWITCH terminator is the final position of that same block. Retain
       the last node for repeated use, not a dense per-instruction array.
       Stable producer node IDs are still stored on s->values[]. */
    if (flat == s->shared_lazy_flat)
      return s->shared_lazy_node ? air_cir_node(a, (int32_t)s->shared_lazy_node) : NULL;
    if (flat < s->shared_lazy_flat || flat > INT32_MAX)
      fe_error(i->loc, "out-of-order lazy shared CIR staging");
    s->shared_lazy_flat = (uint32_t)flat;
    s->shared_lazy_node = 0;
  } else {
    if (!s->shared_map) return NULL;
    if (s->shared_map[flat]) return air_cir_node(a, (int32_t)s->shared_map[flat]);
  }
  if (!shared_node_used((CirOp)i->op) && !(s->cross && i->op == CIR_LOCAL && s->values[i->id].virtual_local))
    return NULL;
  AirCirNode *n = air_cir_new(a, cir_op_to_shared(i->op),
                             cir_type_to_shared(i->type));
  if (!n)
    fe_error(i->loc, "out of memory staging shared CIR node");
  shared_node_fill(s, n, i, bid);
  if (lazy) s->shared_lazy_node = (uint32_t)n->idx;
  else s->shared_map[flat] = (uint32_t)n->idx;
  if (i->id)
    s->values[i->id].shared_node = n->idx;
  shared_node_tables(s, n, i);
  return n;
}

static void cir_stage_shared_function(Fn *s) {
  AirCirArena *a = s->shared_cir;
  if (!a)
    return;
  const CirFn *c = s->src;
  air_cir_reset(a, AIR_CIR_DIALECT_C23);
  air_cir_set_target(a,
      s->target == CIR_TARGET_RV64 ? AIR_CIR_TARGET_RV64 :
      s->target == CIR_TARGET_AARCH64 ? AIR_CIR_TARGET_AARCH64 :
      s->target == CIR_TARGET_S390X ? AIR_CIR_TARGET_S390X :
      s->target == CIR_TARGET_E2K ? AIR_CIR_TARGET_E2K :
      AIR_CIR_TARGET_X86_64);

  size_t total = 0;
  for (size_t j = 0; j < c->len; ++j)
    total += c->blocks[j].len;
  if (!total)
    return;
  if (total > (size_t)INT32_MAX)
    fe_error(s->at, "shared CIR instruction count overflow");

  const bool lazy = s->target == CIR_TARGET_X86_64;
  if (!lazy) {
    air_cir_reserve(a, (int32_t)total + 1);
    s->shared_air_ids = malloc(((size_t)total + 1) * sizeof(*s->shared_air_ids));
    s->shared_map = calloc((size_t)total + 1, sizeof(*s->shared_map));
    if (!s->shared_air_ids || !s->shared_map)
      fe_error(s->at, "out of memory staging shared CIR value map");
    for (size_t i = 0; i <= total; ++i)
      s->shared_air_ids[i] = -1;
  } else {
    /* The shared hazard certificate is RISC-only. x64 needs neither its
       reverse AIR-ID map nor eager node chunks for unused instructions.
       air_cir_new() grows stable chunks on demand; reset retains them. */
    s->shared_lazy_flat = s->shared_lazy_node = 0;
  }
  for (size_t j = 0; j < c->len; ++j)
    if (!air_cir_block_add(a, (uint32_t)(j + 1)))
      fe_error(s->at, "out of memory allocating shared CIR block");

  if (lazy)
    return; /* shared_node_at() materializes what lowering asks for */

  /* Full staging for targets whose hazard certificate needs the arena. */
  size_t flat = 0;
  for (size_t j = 0; j < c->len; ++j) {
    const CirBlock *b = &c->blocks[j];
    for (size_t k = 0; k < b->len; ++k) {
      const CirInst *i = &b->inst[k];
      AirCirNode *n = air_cir_new(a, cir_op_to_shared(i->op),
                                  cir_type_to_shared(i->type));
      if (!n)
        fe_error(i->loc, "out of memory allocating shared CIR node");
      shared_node_fill(s, n, i, (uint32_t)(j + 1));
      s->shared_map[++flat] = (uint32_t)n->idx;
      if (i->id)
        s->values[i->id].shared_node = n->idx;
    }
  }

  /* Link resolved operand node IDs, call argument side tables, and storage
     homes, then emit into dense execution order and seal blocks. */
  size_t pos = 0;
  for (size_t j = 0; j < c->len; ++j) {
    const CirBlock *b = &c->blocks[j];
    int32_t term_idx = 0;
    uint32_t s0 = 0, s1 = 0;
    uint8_t nsucc = 0;
    for (size_t k = 0; k < b->len; ++k) {
      const CirInst *i = &b->inst[k];
      AirCirNode *n = air_cir_node(a, (int32_t)pos++ + 1);
      if (i->a)
        n->a = s->values[i->a].shared_node;
      if (i->b)
        n->b = s->values[i->b].shared_node;
      if (i->op == CIR_ATOMIC_OP && i->imm == C_ATOMIC_COMPARE && i->hi)
        n->c = s->values[(CirId)i->hi].shared_node;
      if (i->op == CIR_VECTOR_BLENDV) {
        n->c = s->values[cir_arg(i, 0)].shared_node;
        n->subop = i->subop;
      }
      if ((i->op == CIR_LOAD || i->op == CIR_STORE) && i->a && s->values[i->a].shared_home)
        n->home_id = s->values[i->a].shared_home;
      shared_node_tables(s, n, i);
      air_cir_emit(a, n);
      if (k + 1 == b->len) {
        term_idx = n->idx;
        if (i->op == CIR_JUMP) {
          s0 = i->yes;
          nsucc = 1;
        } else if (i->op == CIR_BRANCH) {
          s0 = i->yes;
          s1 = i->no;
          nsucc = 2;
        }
      }
    }
    air_cir_block_seal(a, (uint32_t)(j + 1), term_idx, s0, s1, nsucc);
  }

  if (getenv("AIR_SHARED_CIR_VERIFY") || getenv("AIR_SHARED_CIR_TRACE")) {
    AirCirVerifyError verr = {0};
    if (!air_cir_validate(a, &verr))
      fe_error(s->at, "shared Apter CIR verification failed in %s (node %d): %s",
               c->name, verr.node_idx, verr.message ? verr.message : "invalid");
    if (!air_cir_analyze_hazards(a))
      fe_error(s->at, "shared Apter CIR hazard analysis failed in %s", c->name);
  }
}

/* Preserve typed constant interior frame addresses directly as AIR_FRAME_ADDR.
 * The RISC displacement planner otherwise deliberately rejects FRAME_ADDR as
 * an ADD base and downstream AA/slot recognition has to recover the chain.
 * This is exact pointer arithmetic, not an alias or escape certificate:
 * require current immutable AIR operands, never VGET or loaded pointer homes.
 * RISC native frames are fixed (alloca/VLA are unsupported); both offsets
 * must lie inside the already allocated logical negative frame extent. */
static bool cir_try_risc_frame_ptradd(Fn *s, const AirCirNode *n,
                                      unsigned a, unsigned b, unsigned *out) {
  uint64_t sum;
  if(!air_cir_frame_ptradd_offset(n,&s->f,a,b,&sum))return false;
  if(!s->f.v[b].imm){*out=a;return true;} /* do not map two CIR nodes to one AIR ID */
  s->cur_shared_id=n->idx;
  *out=cir_emit_scalar(s,(AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=sum});
  s->cur_shared_id=0;
  if(s->verbose_asm)s->direct_frame_offsets++;
  return true;
}

static bool cir_try_lower_shared_apter(Fn *s, const CirInst *i,
                                       unsigned a, unsigned b,
                                       unsigned *result) {
  const AirCirNode *sn = s->cur_shared_node;
  if (!sn)
    return false;
  switch ((AirCirOp)sn->op) {
  case AIR_CIR_OP_LOAD:
  case AIR_CIR_OP_STORE:
  case AIR_CIR_OP_ADD:
  case AIR_CIR_OP_PTRADD:
  case AIR_CIR_OP_SUB:
  case AIR_CIR_OP_MUL:
  case AIR_CIR_OP_DIV:
  case AIR_CIR_OP_MOD:
  case AIR_CIR_OP_SHL:
  case AIR_CIR_OP_SHR:
  case AIR_CIR_OP_AND:
  case AIR_CIR_OP_OR:
  case AIR_CIR_OP_XOR:
  case AIR_CIR_OP_NEG:
  case AIR_CIR_OP_BNOT:
  case AIR_CIR_OP_EQ:
  case AIR_CIR_OP_NE:
  case AIR_CIR_OP_LT:
  case AIR_CIR_OP_LE:
  case AIR_CIR_OP_GT:
  case AIR_CIR_OP_GE:
    break;
  default:
    return false;
  }

  if(s->direct_risc_frame_offsets&&cir_try_risc_frame_ptradd(s,sn,a,b,result)){
    s->shared_lowered_count++;
    return true;
  }

  /* The x64 profile emits x86-only segment/atomic ops. Other targets keep the
   * generic profile so they fall back to the target-aware legacy lowering
   * (which rejects those forms with a frontend diagnostic). */
  AirCirLowerPolicy policy = s->target == CIR_TARGET_X86_64
      ? air_cir_policy_c23_x64() : air_cir_policy_c23_generic();
  policy.signed_nsw = s->wrapv ? 0u : 1u;
  policy.native_i32 = use_native_i32(s) ? 1u : 0u;
  AirCirType lhs_ty = i->a ? cir_type_to_shared(s->values[i->a].type)
                           : air_cir_type_void();
  s->cur_shared_id = sn->idx;
  s->shared_mem_tag=(i->op==CIR_LOAD||i->op==CIR_STORE)?(unsigned)i->imm:0;
  bool lowered = air_cir_lower_node(s, cir_emit_scalar, &policy, sn, lhs_ty, a, b, 0, result);
  s->cur_shared_id = 0;
  s->shared_mem_tag=0;
  if (!lowered)
    return false;

  s->shared_lowered_count++;
  if (i->op == CIR_STORE && !(i->type.flags & (CIR_SEG_MASK | CIR_ATOMIC))) {
    if (s->forward_local_stores && s->values[i->a].private_bytes &&
        same_forwarded_type(i->type, s->values[i->b].type)) {
      s->stored_local = i->a;
      s->stored_value = b;
      s->stored_type = i->type;
    }
  }
  return true;
}

/* ---- Shared switch terminator emission ---- */
typedef struct {
  Fn *s;
  AirBlock *out;
} CirSharedSwitchCtx;

/* Materialize AIR_SWITCH from the shared typed switch table. AirCirBlock ids
 * mirror C23 block numbers (staged 1:1 in cir_stage_shared_function), so they
 * map through blockmap exactly like the legacy CIR dispatch. */
static bool cir_emit_shared_switch(void *ctx, unsigned value,
                                   const AirCirSwitchDesc *desc,
                                   const AirCirSwitchCase *cases) {
  CirSharedSwitchCtx *x = ctx;
  Fn *s = x->s;
  AirBlock *out = x->out;
  AirFunction *f = &s->f;
  if (desc->fallback_block > s->src->len)
    return false;
  for (uint32_t k = 0; k < desc->count; ++k)
    if (!cases[k].target_block || cases[k].target_block > s->src->len)
      return false;
  unsigned start = f->nswitch_cases;
  if (desc->count > AIR_MAX_VALUES - start ||
      !air_switch_reserve(f, f->nswitches + 1, start + desc->count))
    fe_error(s->at, "CIR to AIR: cannot allocate switch in %s", s->src->name);
  out->exit = AIR_SWITCH;
  out->target = f->nswitches++;
  out->result = value;
  f->switches[out->target] = (AirSwitch){
    start, desc->count, s->blockmap[desc->fallback_block]};
  for (uint32_t k = 0; k < desc->count; ++k)
    f->switch_cases[f->nswitch_cases++] = (AirSwitchCase){
      cases[k].key, s->blockmap[cases[k].target_block], cases[k].span};
  if (getenv("AIR_SHARED_CIR_TRACE"))
    fprintf(stderr, "shared-cir-switch: C23 %s cases=%u fallback=%u\n",
            s->src->name, desc->count, desc->fallback_block);
  return true;
}

/* ---- Shared call emission ---- */
/* Convert the shared value type back to the C23 type fields the ABI helpers
 * read (only kind/flags/bits/size/align/abi are consumed). */
static CirType cir_type_from_shared(AirCirType t) {
  CirType out = {
    .kind = t.kind == AIR_CIR_TY_FLOAT ? CIR_FLOAT
          : t.kind == AIR_CIR_TY_PTR ? CIR_PTR
          : t.kind == AIR_CIR_TY_AGG ? CIR_AGG
          : t.kind == AIR_CIR_TY_VOID ? CIR_VOID : CIR_INT,
    .abi = (uint8_t)t.abi,
    .bits = t.bits,
    .size = t.size,
    .align = t.align,
  };
  if (t.flags & AIR_CIR_TF_UNSIGNED) out.flags |= CIR_UNSIGNED;
  if (t.flags & AIR_CIR_TF_BOOL) out.flags |= CIR_BOOL;
  if (t.flags & AIR_CIR_TF_BY_MEMORY) out.flags |= CIR_BY_MEMORY;
  if (t.flags & AIR_CIR_TF_VOLATILE) out.flags |= CIR_VOLATILE;
  if (t.flags & AIR_CIR_TF_ATOMIC) out.flags |= CIR_ATOMIC;
  if (t.flags & AIR_CIR_TF_SEG_FS) out.flags |= CIR_SEG_FS;
  if (t.flags & AIR_CIR_TF_SEG_GS) out.flags |= CIR_SEG_GS;
  return out;
}

/* Materialize a direct fixed-prototype call from the shared call side table.
 * Restricted to x86-64, scalar int/pointer/bool/F32/F64 arguments and return,
 * no variadic/ms_abi/returns-twice/hidden return. Everything else falls back
 * to the legacy CIR call path. */
static bool cir_emit_shared_call(void *ctx, const AirCirCallDesc *desc,
                                 const unsigned *arg_values,
                                 const uint8_t *arg_abi,
                                 const AirCirType *arg_types,
                                 AirCirType result_type, unsigned callee,
                                 unsigned *result_out) {
  Fn *s = ctx;
  AirFunction *f = &s->f;
  bool direct = desc->callee_sym != NULL;
  if ((!direct && callee == 0) || s->target != CIR_TARGET_X86_64)
    return false;
  if (desc->flags & (AIR_CIR_CALL_MS_ABI | AIR_CIR_CALL_RETURNS_TWICE))
    return false;
  if (direct && posit_runtime_name(desc->callee_sym))
    return false;
  CirType ret = cir_type_from_shared(result_type);
  if (ret.kind == CIR_VOID || reg_abi(ret) || empty_abi(ret))
    return false;
  /* Aggregate returns by memory get the implicit sret pointer argument. */
  bool hidden = bymemory(ret) && !air_x87_result_slots(ret.abi);
  if (hidden) {
    if (ret.kind != CIR_AGG || ret.size == 0)
      return false;
  } else if (ret.kind == CIR_AGG || bymemory(ret)) {
    return false;
  } else if (fp(ret)) {
    if (ret.bits != 32 && ret.bits != 64)
      return false;
  } else if (!((ret.kind == CIR_INT || ret.kind == CIR_PTR) &&
               ret.bits > 0 && ret.bits <= 64)) {
    return false;
  }
  unsigned gp = 0, sse = 0;
  for (uint32_t k = 0; k < desc->nargs; ++k) {
    CirType at = arg_types ? cir_type_from_shared(arg_types[k]) : (CirType){0};
    if (at.kind == CIR_AGG || bymemory(at) || reg_abi(at) || empty_abi(at))
      return false;
    if (fp(at)) {
      if ((at.bits != 32 && at.bits != 64) || ++sse > 8)
        return false;
    } else if ((at.kind == CIR_INT || at.kind == CIR_PTR) &&
               at.bits > 0 && at.bits <= 64) {
      if (++gp > 6)
        return false;
    } else {
      return false;
    }
  }
  if (desc->nargs && !arg_types)
    return false;

  unsigned start = f->ncall_args;
  if (hidden) {
    unsigned dst = frame(s, ret.size, ret.align);
    arg_push(s, (AirCallArg){.val = dst});
    ret = ptr_type();
  }
  unsigned fixed_slots = f->ncall_args - start;
  for (uint32_t k = 0; k < desc->nargs; ++k) {
    CirType at = cir_type_from_shared(arg_types[k]);
    arg_push(s, (AirCallArg){.val = arg_values[k],
                             .is_f64 = fp(at) ? AIR_ARG_F64 : 0});
    if (k < desc->nfixed)
      fixed_slots = f->ncall_args - start;
  }
  f->calls = more(f->calls, &f->callcap, f->ncalls + 1, sizeof *f->calls);
  unsigned ci = f->ncalls++;
  bool variadic = (desc->flags & AIR_CIR_CALL_VARIADIC) != 0;
  f->calls[ci] = (AirCall){
    .arg_start = start,
    .nargs = f->ncall_args - start,
    .ret_f64 = fp(ret),
    .is_short = direct ? 1 : 0,
    .short_data_idx = direct ? (int)symbol(s->symbols, desc->callee_sym, false) : 0,
    .is_vararg = variadic,
    .vararg_fixed = variadic ? fixed_slots : 0,
  };
  if (variadic && s->f.x64_skip_rax_setup &&
      (desc->flags & AIR_CIR_CALL_PRIVATE_DIRECT))
    f->calls[ci].x64_skip_rax_setup = 1;
  unsigned value = put(s, AIR_CALL, word(s, ret), callee, 0, (int)ci, 0);
  *result_out = normalize_abi(s, value, ret);
  if (getenv("AIR_SHARED_CIR_TRACE")) {
    (void)arg_abi;
    fprintf(stderr, "shared-cir-call: C23 %s nargs=%u ret=%s vararg=%u/%u/%u\n",
            direct ? desc->callee_sym : "(indirect)", desc->nargs,
            fp(ret) ? "fp" : "int", desc->vararg_gpr, desc->vararg_fpr,
            desc->vararg_stack);
  }
  return true;
}
