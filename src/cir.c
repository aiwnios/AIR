/* Shared typed, effect-aware Apter CIR implementation.
 * See include/air/cir.h for data-layout and contract details. */
#include "air/memory_ops.h"
#include "air/cir.h"
#include "air/abi_profile.h"
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static void *cir_grow_vec(void *old, uint32_t *cap, uint32_t need, size_t elem_sz) {
  if (need <= *cap)
    return old;
  uint32_t next = *cap ? *cap : 8u;
  while (next < need) {
    if (next > UINT32_MAX / 2u) {
      next = need;
      break;
    }
    next *= 2u;
  }
  if ((size_t)next > SIZE_MAX / elem_sz)
    return NULL;
  void *p = realloc(old, (size_t)next * elem_sz);
  if (!p)
    return NULL;
  *cap = next;
  return p;
}

static bool cir_add_chunk(AirCirArena *a) {
  if (a->nchunk >= a->chunk_cap) {
    int32_t next = a->chunk_cap ? a->chunk_cap * 2 : 4;
    if (next <= a->chunk_cap || (size_t)next > SIZE_MAX / sizeof(AirCirChunk *))
      return false;
    AirCirChunk **p = (AirCirChunk **)realloc(a->chunk, (size_t)next * sizeof(AirCirChunk *));
    if (!p)
      return false;
    a->chunk = p;
    a->chunk_cap = next;
  }
  AirCirChunk *ch = (AirCirChunk *)malloc(sizeof(AirCirChunk));
  if (!ch)
    return false;
  a->chunk[a->nchunk++] = ch;
  a->cap = a->nchunk * (int32_t)AIR_CIR_CHUNK_SZ;
  return true;
}

static bool cir_order_reserve(AirCirArena *a, int32_t need) {
  if (need <= a->order_cap)
    return true;
  int32_t next = a->order_cap ? a->order_cap * 2 : 64;
  while (next < need) {
    if (next > INT32_MAX / 2) {
      next = need;
      break;
    }
    next *= 2;
  }
  int32_t *p = (int32_t *)realloc(a->order, (size_t)next * sizeof(int32_t));
  if (!p)
    return false;
  a->order = p;
  a->order_cap = next;
  return true;
}

static void cir_init_sentinel(AirCirArena *a) {
  AirCirNode *sent = air_cir_node(a, AIR_CIR_HEAD);
  memset(sent, 0, sizeof(*sent));
  sent->idx = AIR_CIR_HEAD;
  sent->order_pos = 0;
  sent->op = AIR_CIR_OP_NOP;
  sent->prev = AIR_CIR_HEAD;
  sent->next = AIR_CIR_HEAD;
  a->order[0] = AIR_CIR_HEAD;
  a->n_order = 1;
  a->n = 0;
}

void air_cir_init(AirCirArena *a, AirCirDialect dialect) {
  if (!a)
    return;
  memset(a, 0, sizeof(*a));
  a->dialect = (uint8_t)dialect;
  if (!cir_order_reserve(a, 64) || !cir_add_chunk(a))
    return;
  cir_init_sentinel(a);
}

void air_cir_reset(AirCirArena *a, AirCirDialect dialect) {
  if (!a)
    return;
  a->dialect = (uint8_t)dialect;
  a->nblocks = 0;
  a->nhomes = 0;
  a->ncalls = 0;
  a->ncall_args = 0;
  a->nswitches = 0;
  a->nswitch_cases = 0;
  a->nasms = 0;
  a->nhazards = 0;
  a->hazards_valid = 0;
  a->hazards_by_block = 0;
  a->order_dirty = 0;
  if (!a->chunk || a->nchunk == 0) {
    if (!cir_order_reserve(a, 64) || !cir_add_chunk(a))
      return;
  } else if (!a->order && !cir_order_reserve(a, 64)) {
    return;
  }
  /* Retain allocated chunk[0..] and side-table capacities for zero-churn reuse. */
  cir_init_sentinel(a);
}

void air_cir_set_target(AirCirArena *a, AirCirTarget target) {
  if (!a || target > AIR_CIR_TARGET_E2K || a->target == (uint8_t)target)
    return;
  a->target = (uint8_t)target;
  a->hazards_valid = 0; /* register masks are recomputed on demand */
}

void air_cir_free(AirCirArena *a) {
  if (!a)
    return;
  for (int32_t i = 0; i < a->nchunk; ++i)
    free(a->chunk[i]);
  free(a->chunk);
  free(a->order);
  free(a->blocks);
  free(a->homes);
  free(a->calls);
  free(a->call_args);
  free(a->call_arg_types);
  free(a->call_arg_abi);
  free(a->switches);
  free(a->switch_cases);
  free(a->asms);
  free(a->hazards);
  memset(a, 0, sizeof(*a));
}

void air_cir_reserve(AirCirArena *a, int32_t extra) {
  if (!a || extra <= 0)
    return;
  if (!a->chunk || a->nchunk == 0)
    air_cir_init(a, (AirCirDialect)a->dialect);
  while (a->n + extra >= a->cap) {
    if (!cir_add_chunk(a))
      return;
  }
}

AirCirNode *air_cir_new(AirCirArena *a, AirCirOp op, AirCirType value_type) {
  if (!a)
    return NULL;
  if (!a->chunk || a->nchunk == 0)
    air_cir_init(a, (AirCirDialect)a->dialect);
  if (a->n + 1 >= a->cap && !cir_add_chunk(a))
    return NULL;
  int32_t idx = ++a->n;
  AirCirNode *n = air_cir_node(a, idx);
  memset(n, 0, sizeof(*n));
  n->idx = idx;
  n->order_pos = -1;
  n->op = (uint16_t)op;
  n->dialect = a->dialect;
  n->value_type = value_type;
  n->storage_type = value_type;

  /* Match c/cir.h physical chain: head->next is newest, head->prev is oldest
   * (first in execution order). */
  int32_t front = air_cir_node(a, AIR_CIR_HEAD)->next;
  n->prev = AIR_CIR_HEAD;
  n->next = front;
  air_cir_node(a, AIR_CIR_HEAD)->next = idx;
  if (front > 0 && front <= a->n)
    air_cir_node(a, front)->prev = idx;
  else
    air_cir_node(a, AIR_CIR_HEAD)->prev = idx;

  air_cir_refresh_node_effects(a, n);
  a->hazards_valid = 0;
  a->order_dirty = 1;
  return n;
}

void air_cir_emit(AirCirArena *a, AirCirNode *n) {
  if (!a || !n || n->idx <= 0 || n->idx > a->n)
    return;
  air_cir_refresh_node_effects(a, n);
  if (n->order_pos >= 0)
    return;
  if (!cir_order_reserve(a, a->n_order + 2))
    return;
  int32_t pos = a->n_order++;
  a->order[pos] = n->idx;
  n->order_pos = pos;
  if (n->block > 0 && n->block <= a->nblocks) {
    AirCirBlock *b = &a->blocks[n->block - 1u];
    if (b->first_order == 0)
      b->first_order = (uint32_t)pos;
    b->last_order = (uint32_t)pos;
  }
  a->hazards_valid = 0;
}

void air_cir_remove(AirCirArena *a, int32_t idx) {
  if (!a || idx <= 0 || idx > a->n)
    return;
  AirCirNode *n = air_cir_node(a, idx);
  int32_t p = n->prev;
  int32_t nx = n->next;
  if (p >= 0 && p <= a->n)
    air_cir_node(a, p)->next = nx;
  if (nx >= 0 && nx <= a->n)
    air_cir_node(a, nx)->prev = p;
  n->op = AIR_CIR_OP_NOP;
  n->order_pos = -1;
  n->mem_effect = AIR_CIR_MEM_NONE;
  n->mem_order = AIR_CIR_ORD_NONE;
  n->ctrl_effect = AIR_CIR_CTRL_NONE;
  n->hazard_flags = AIR_CIR_HAZ_NONE;
  a->order_dirty = 1;
  a->hazards_valid = 0;
}

void air_cir_rebuild_order(AirCirArena *a) {
  if (!a || !a->chunk || a->nchunk == 0)
    return;
  if (!cir_order_reserve(a, a->n + 2))
    return;
  for (uint32_t b = 0; b < a->nblocks; ++b) {
    a->blocks[b].first_order = 0;
    a->blocks[b].last_order = 0;
  }
  a->order[0] = AIR_CIR_HEAD;
  air_cir_node(a, AIR_CIR_HEAD)->order_pos = 0;
  int32_t pos = 1;
  int32_t cur = air_cir_node(a, AIR_CIR_HEAD)->prev;
  int32_t guard = 0;
  while (cur != AIR_CIR_HEAD && cur > 0 && cur <= a->n && guard++ <= a->n) {
    AirCirNode *n = air_cir_node(a, cur);
    if (n->order_pos >= 0 && n->op != AIR_CIR_OP_NOP) {
      a->order[pos] = cur;
      n->order_pos = pos;
      if (n->block > 0 && n->block <= a->nblocks) {
        AirCirBlock *b = &a->blocks[n->block - 1u];
        if (b->first_order == 0)
          b->first_order = (uint32_t)pos;
        b->last_order = (uint32_t)pos;
      }
      ++pos;
    }
    cur = n->prev;
  }
  a->n_order = pos;
  a->order_dirty = 0;
  a->hazards_valid = 0;
}

uint32_t air_cir_block_add(AirCirArena *a, uint32_t source_block_id) {
  if (!a)
    return 0;
  AirCirBlock *p = (AirCirBlock *)cir_grow_vec(a->blocks, &a->block_cap,
                                               a->nblocks + 1u, sizeof(*p));
  if (!p)
    return 0;
  a->blocks = p;
  uint32_t id = ++a->nblocks;
  a->blocks[id - 1u] = (AirCirBlock){
    .id = id,
    .source_block_id = source_block_id,
  };
  return id;
}

void air_cir_block_seal(AirCirArena *a, uint32_t block_id, int32_t term_node,
                        uint32_t succ0, uint32_t succ1, uint8_t nsucc) {
  if (!a || block_id == 0 || block_id > a->nblocks)
    return;
  AirCirBlock *b = &a->blocks[block_id - 1u];
  b->term_node = term_node > 0 ? (uint32_t)term_node : 0u;
  b->succ[0] = succ0;
  b->succ[1] = succ1;
  b->nsucc = nsucc > 2u ? 2u : nsucc;
}

uint32_t air_cir_home_add(AirCirArena *a, AirCirStorageHome home) {
  if (!a)
    return 0;
  AirCirStorageHome *p = (AirCirStorageHome *)cir_grow_vec(
      a->homes, &a->home_cap, a->nhomes + 1u, sizeof(*p));
  if (!p)
    return 0;
  a->homes = p;
  uint32_t id = ++a->nhomes;
  home.id = id;
  a->homes[id - 1u] = home;
  a->hazards_valid = 0;
  return id;
}

/* ABI preset for the arena's register file; x86-64 call flags further select
 * the Microsoft or TempleOS conventions. */
static AirAbiPreset cir_target_abi_preset(uint8_t target, uint16_t cflags) {
  if (target == AIR_CIR_TARGET_RV64)
    return AIR_ABI_LP64D;
  if (target == AIR_CIR_TARGET_AARCH64)
    return AIR_ABI_AAPCS64;
  if (target == AIR_CIR_TARGET_S390X)
    return AIR_ABI_S390X;
  if (target == AIR_CIR_TARGET_E2K)
    return AIR_ABI_E2K;
  if (cflags & AIR_CIR_CALL_MS_ABI)
    return AIR_ABI_MS;
  if (cflags & AIR_CIR_CALL_TEMPLEOS_ABI)
    return AIR_ABI_TEMPLEOS_PEEPHOLE;
  return AIR_ABI_SYSV;
}

/* Place one argument: FP arguments use FP registers unless the ABI passes
 * variadic FP in integer registers (RV64), otherwise the first free register
 * of the class; exhausted classes go to the stack. */
static AirCirArgAbi cir_classify_call_arg(const AirAbiProfile *p, AirCirType t,
                                          bool variadic, unsigned *gp,
                                          unsigned *fpr) {
  if (t.kind == AIR_CIR_TY_AGG || t.kind == AIR_CIR_TY_VEC)
    return AIR_CIR_ARG_ABI_MEMORY;
  if (p->push_all_args)
    return AIR_CIR_ARG_ABI_STACK;
  bool fp_reg = t.kind == AIR_CIR_TY_FLOAT &&
                !(variadic && p->variadic_fp_in_gpr);
  if (fp_reg) {
    if (*fpr < p->n_fp_arg_regs) {
      (*fpr)++;
      return AIR_CIR_ARG_ABI_FPR;
    }
    return AIR_CIR_ARG_ABI_STACK;
  }
  if (*gp < p->n_int_arg_regs) {
    (*gp)++;
    return AIR_CIR_ARG_ABI_GPR;
  }
  return AIR_CIR_ARG_ABI_STACK;
}

uint32_t air_cir_call_add(AirCirArena *a, AirCirCallDesc desc,
                          const uint32_t *args, const AirCirType *arg_types) {
  if (!a)
    return 0;
  uint32_t start = a->ncall_args;
  desc.vararg_gpr = desc.vararg_fpr = desc.vararg_stack = 0;
  AirAbiProfile prof;
  air_abi_profile_init_preset(cir_target_abi_preset(a->target, desc.flags), &prof);
  unsigned gp_used = 0, fpr_used = 0;
  if (desc.nargs > 0) {
    if (desc.nargs > UINT32_MAX - start)
      return 0;
    uint32_t need = start + desc.nargs;
    /* Grow every parallel table before committing the shared capacity: a
     * failed allocation must not leave call_arg_cap larger than the type or
     * ABI array it describes. */
    uint32_t new_cap = a->call_arg_cap;
    uint32_t *ap = (uint32_t *)cir_grow_vec(a->call_args, &new_cap,
                                            need, sizeof(*ap));
    if (!ap)
      return 0;
    a->call_args = ap;
    if (new_cap != a->call_arg_cap || !a->call_arg_types) {
      AirCirType *tp = (AirCirType *)realloc(
          a->call_arg_types, (size_t)new_cap * sizeof(*tp));
      if (!tp)
        return 0;
      a->call_arg_types = tp;
    }
    if (new_cap != a->call_arg_cap || !a->call_arg_abi) {
      uint8_t *xp = (uint8_t *)realloc(
          a->call_arg_abi, (size_t)new_cap * sizeof(*xp));
      if (!xp)
        return 0;
      a->call_arg_abi = xp;
    }
    a->call_arg_cap = new_cap;
    bool is_variadic = (desc.flags & AIR_CIR_CALL_VARIADIC) != 0;
    for (uint32_t i = 0; i < desc.nargs; ++i) {
      a->call_args[start + i] = args ? args[i] : 0u;
      AirCirType at = arg_types ? arg_types[i] : air_cir_type_void();
      a->call_arg_types[start + i] = at;
      bool variadic = is_variadic && i >= desc.nfixed;
      AirCirArgAbi cls = cir_classify_call_arg(&prof, at, variadic,
                                               &gp_used, &fpr_used);
      a->call_arg_abi[start + i] = (uint8_t)cls;
      if (variadic) {
        if (cls == AIR_CIR_ARG_ABI_GPR && desc.vararg_gpr < UINT8_MAX)
          desc.vararg_gpr++;
        else if (cls == AIR_CIR_ARG_ABI_FPR && desc.vararg_fpr < UINT8_MAX)
          desc.vararg_fpr++;
        else if (desc.vararg_stack < UINT8_MAX)
          desc.vararg_stack++;
      }
    }
    a->ncall_args = need;
  }
  AirCirCallDesc *cp = (AirCirCallDesc *)cir_grow_vec(
      a->calls, &a->call_cap, a->ncalls + 1u, sizeof(*cp));
  if (!cp)
    return 0;
  a->calls = cp;
  desc.arg_start = start;
  uint32_t idx = a->ncalls++;
  a->calls[idx] = desc;
  return idx + 1u; /* 1-based side-table index */
}

uint32_t air_cir_switch_add(AirCirArena *a, uint32_t fallback_block,
                            const AirCirSwitchCase *cases, uint32_t count) {
  if (!a)
    return 0;
  uint32_t start = a->nswitch_cases;
  if (count > 0) {
    if (count > UINT32_MAX - start)
      return 0;
    AirCirSwitchCase *cp = (AirCirSwitchCase *)cir_grow_vec(
        a->switch_cases, &a->switch_case_cap, start + count, sizeof(*cp));
    if (!cp)
      return 0;
    a->switch_cases = cp;
    if (cases)
      memcpy(a->switch_cases + start, cases, (size_t)count * sizeof(*cases));
    else
      memset(a->switch_cases + start, 0, (size_t)count * sizeof(*cases));
    a->nswitch_cases = start + count;
  }
  AirCirSwitchDesc *sp = (AirCirSwitchDesc *)cir_grow_vec(
      a->switches, &a->switch_cap, a->nswitches + 1u, sizeof(*sp));
  if (!sp)
    return 0;
  a->switches = sp;
  uint32_t idx = a->nswitches++;
  a->switches[idx] = (AirCirSwitchDesc){
    .case_start = start,
    .count = count,
    .fallback_block = fallback_block,
  };
  return idx + 1u;
}

uint32_t air_cir_asm_add(AirCirArena *a, AirCirAsmDesc desc) {
  if (!a)
    return 0;
  AirCirAsmDesc *p = (AirCirAsmDesc *)cir_grow_vec(
      a->asms, &a->asm_cap, a->nasms + 1u, sizeof(*p));
  if (!p)
    return 0;
  a->asms = p;
  uint32_t idx = a->nasms++;
  a->asms[idx] = desc;
  return idx + 1u;
}

const char *air_cir_op_name(uint16_t op) {
  static const char *const names[AIR_CIR_OP_COUNT] = {
    [AIR_CIR_OP_NOP]                 = "nop",
    [AIR_CIR_OP_PARAM]               = "param",
    [AIR_CIR_OP_CONST]               = "const",
    [AIR_CIR_OP_FCONST]              = "fconst",
    [AIR_CIR_OP_LOCAL]               = "local",
    [AIR_CIR_OP_SYMBOL]              = "symbol",
    [AIR_CIR_OP_TLS_ADDR]            = "tls_addr",
    [AIR_CIR_OP_LABEL_MARK]          = "label_mark",
    [AIR_CIR_OP_LABEL_ADDR]          = "label_addr",
    [AIR_CIR_OP_FRAME_ADDRESS]       = "frame_address",
    [AIR_CIR_OP_RETURN_ADDRESS]      = "return_address",
    [AIR_CIR_OP_VGET]                = "vget",
    [AIR_CIR_OP_VSET]                = "vset",
    [AIR_CIR_OP_REG_GET]             = "reg_get",
    [AIR_CIR_OP_REG_SET]             = "reg_set",
    [AIR_CIR_OP_LOAD]                = "load",
    [AIR_CIR_OP_STORE]               = "store",
    [AIR_CIR_OP_COPY]                = "copy",
    [AIR_CIR_OP_ALLOCA]              = "alloca",
    [AIR_CIR_OP_VLA_ALLOC]           = "vla_alloc",
    [AIR_CIR_OP_STACK_SAVE]          = "stack_save",
    [AIR_CIR_OP_STACK_RESTORE]       = "stack_restore",
    [AIR_CIR_OP_CAST]                = "cast",
    [AIR_CIR_OP_TO_BOOL]             = "to_bool",
    [AIR_CIR_OP_SELECT]              = "select",
    [AIR_CIR_OP_ADD]                 = "add",
    [AIR_CIR_OP_SUB]                 = "sub",
    [AIR_CIR_OP_MUL]                 = "mul",
    [AIR_CIR_OP_DIV]                 = "div",
    [AIR_CIR_OP_MOD]                 = "mod",
    [AIR_CIR_OP_SHL]                 = "shl",
    [AIR_CIR_OP_SHR]                 = "shr",
    [AIR_CIR_OP_AND]                 = "and",
    [AIR_CIR_OP_OR]                  = "or",
    [AIR_CIR_OP_XOR]                 = "xor",
    [AIR_CIR_OP_NEG]                 = "neg",
    [AIR_CIR_OP_BNOT]                = "bnot",
    [AIR_CIR_OP_LNOT]                = "lnot",
    [AIR_CIR_OP_PTRADD]              = "ptradd",
    [AIR_CIR_OP_EQ]                  = "eq",
    [AIR_CIR_OP_NE]                  = "ne",
    [AIR_CIR_OP_LT]                  = "lt",
    [AIR_CIR_OP_LE]                  = "le",
    [AIR_CIR_OP_GT]                  = "gt",
    [AIR_CIR_OP_GE]                  = "ge",
    [AIR_CIR_OP_CALL]                = "call",
    [AIR_CIR_OP_JUMP]                = "jump",
    [AIR_CIR_OP_BRANCH]              = "branch",
    [AIR_CIR_OP_RETURN]              = "return",
    [AIR_CIR_OP_UNREACHABLE]         = "unreachable",
    [AIR_CIR_OP_INDIRECT_JUMP]       = "indirect_jump",
    [AIR_CIR_OP_SWITCH]              = "switch",
    [AIR_CIR_OP_GNU_SETJMP]          = "gnu_setjmp",
    [AIR_CIR_OP_GNU_LONGJMP]         = "gnu_longjmp",
    [AIR_CIR_OP_ASM]                 = "asm",
    [AIR_CIR_OP_RAW_BYTES]           = "raw_bytes",
    [AIR_CIR_OP_X64_PAUSE]           = "x64_pause",
    [AIR_CIR_OP_PREFETCH]             = "prefetch",
    [AIR_CIR_OP_BIT_INTRINSIC]       = "bit_intrinsic",
    [AIR_CIR_OP_OVERFLOW]            = "overflow",
    [AIR_CIR_OP_ATOMIC_OP]           = "atomic_op",
    [AIR_CIR_OP_VA_START]            = "va_start",
    [AIR_CIR_OP_VA_COPY]             = "va_copy",
    [AIR_CIR_OP_VA_END]              = "va_end",
    [AIR_CIR_OP_VA_ARG]              = "va_arg",
    [AIR_CIR_OP_VECTOR_LANE]         = "vector_lane",
    [AIR_CIR_OP_VECTOR_SPLAT]        = "vector_splat",
    [AIR_CIR_OP_VECTOR_MEM]          = "vector_mem",
    [AIR_CIR_OP_VECTOR_BLENDV]       = "vector_blendv",
    [AIR_CIR_OP_VECTOR_CMP]          = "vector_cmp",
    [AIR_CIR_OP_VECTOR_MOVEMASK]     = "vector_movemask",
    [AIR_CIR_OP_VECTOR_SHR_BYTES]    = "vector_shr_bytes",
    [AIR_CIR_OP_VECTOR_BITWISE]      = "vector_bitwise",
    [AIR_CIR_OP_VECTOR_MOVNTDQ]      = "vector_movntdq",
    [AIR_CIR_OP_X64_CRC32]           = "x64_crc32",
    [AIR_CIR_OP_X64_BMI]             = "x64_bmi",
    [AIR_CIR_OP_MIN]                 = "min",
    [AIR_CIR_OP_MAX]                 = "max",
    [AIR_CIR_OP_ABS]                 = "abs",
    [AIR_CIR_OP_SQRT]                = "sqrt",
    [AIR_CIR_OP_SQR]                 = "sqr",
    [AIR_CIR_OP_POW]                 = "pow",
    [AIR_CIR_OP_BIT_TEST]            = "bit_test",
    [AIR_CIR_OP_BIT_TEST_SET]        = "bit_test_set",
    [AIR_CIR_OP_BIT_TEST_RESET]      = "bit_test_reset",
    [AIR_CIR_OP_BIT_TEST_COMPLEMENT] = "bit_test_complement",
    [AIR_CIR_OP_SEG_BASE]            = "seg_base",
    [AIR_CIR_OP_F32_PACK_BITS]       = "f32_pack_bits",
    [AIR_CIR_OP_F32_UNPACK_BITS]     = "f32_unpack_bits",
    [AIR_CIR_OP_SUB_CALL]            = "sub_call",
    [AIR_CIR_OP_SUB_PROLOG]          = "sub_prolog",
    [AIR_CIR_OP_SUB_RET]             = "sub_ret",
    [AIR_CIR_OP_BOUNDS_CHECK]        = "bounds_check",
  };
  return op < AIR_CIR_OP_COUNT ? names[op] : NULL;
}

static const AirCirStorageHome *cir_node_home(const AirCirArena *a, const AirCirNode *n) {
  if (!a || !n || n->home_id == 0 || n->home_id > a->nhomes)
    return NULL;
  return &a->homes[n->home_id - 1u];
}

/* Call-clobber masks per producer register file. The x86 masks are the
 * documented GPR sets; AArch64/RV64 derive caller-saved registers from the
 * unified ABI profiles (sp is reserved, so it is never a clobbered value). */
static uint64_t cir_call_clobber_gpr(uint8_t target, uint16_t cflags) {
  if (target == AIR_CIR_TARGET_AARCH64 || target == AIR_CIR_TARGET_RV64 ||
      target == AIR_CIR_TARGET_S390X || target == AIR_CIR_TARGET_E2K) {
    AirAbiProfile p;
    air_abi_profile_init_preset(
        target == AIR_CIR_TARGET_RV64 ? AIR_ABI_LP64D :
        target == AIR_CIR_TARGET_AARCH64 ? AIR_ABI_AAPCS64 :
        target == AIR_CIR_TARGET_S390X ? AIR_ABI_S390X : AIR_ABI_E2K, &p);
    uint64_t reserved = target == AIR_CIR_TARGET_RV64
        ? (UINT64_C(1) << 2)   /* sp (x2) */
        : target == AIR_CIR_TARGET_AARCH64
        ? (UINT64_C(1) << 31) /* sp (x31) */
        : target == AIR_CIR_TARGET_S390X
        ? (UINT64_C(1) << 15) /* sp (r15) */
        : (UINT64_C(1) << 12); /* sp (r12 on E2K) */
    return ~(p.callee_saved_gpr_mask | reserved) & UINT64_C(0xFFFFFFFF);
  }
  if (cflags & AIR_CIR_CALL_MS_ABI)
    return AIR_CIR_X64_MS_CALL_CLOBBER;
  if (cflags & AIR_CIR_CALL_TEMPLEOS_ABI)
    return AIR_CIR_X64_TEMPLE_CALL_CLOBBER;
  return AIR_CIR_X64_SYSV_CALL_CLOBBER;
}

static uint32_t cir_call_clobber_fpr(uint8_t target) {
  if (target == AIR_CIR_TARGET_AARCH64 || target == AIR_CIR_TARGET_RV64 ||
      target == AIR_CIR_TARGET_S390X || target == AIR_CIR_TARGET_E2K) {
    AirAbiProfile p;
    air_abi_profile_init_preset(
        target == AIR_CIR_TARGET_RV64 ? AIR_ABI_LP64D :
        target == AIR_CIR_TARGET_AARCH64 ? AIR_ABI_AAPCS64 :
        target == AIR_CIR_TARGET_S390X ? AIR_ABI_S390X : AIR_ABI_E2K, &p);
    return ~(uint32_t)p.callee_saved_fp_mask;
  }
  return UINT32_MAX;
}

/* Compute exact conservative register, memory, control, and hazard metadata. */
AirCirEffects air_cir_compute_effects(const AirCirArena *a, const AirCirNode *n) {
  AirCirEffects fx;
  memset(&fx, 0, sizeof(fx));
  if (!n)
    return fx;

  const AirCirType st = n->storage_type.kind != AIR_CIR_TY_VOID ? n->storage_type : n->value_type;
  const AirCirStorageHome *home = cir_node_home(a, n);

  /* Derive baseline memory ordering from node and storage type qualifiers. */
  uint8_t ord = n->mem_order;
  if (ord == AIR_CIR_ORD_NONE) {
    if ((st.flags & AIR_CIR_TF_ATOMIC) || (home && home->is_atomic))
      ord = AIR_CIR_ORD_SEQ_CST;
    else if ((st.flags & AIR_CIR_TF_VOLATILE) || (home && home->is_volatile))
      ord = AIR_CIR_ORD_VOLATILE;
  }
  fx.mem_order = ord;

  switch ((AirCirOp)n->op) {
  case AIR_CIR_OP_NOP:
  case AIR_CIR_OP_PARAM:
  case AIR_CIR_OP_CONST:
  case AIR_CIR_OP_FCONST:
  case AIR_CIR_OP_LOCAL:
  case AIR_CIR_OP_SYMBOL:
  case AIR_CIR_OP_LABEL_ADDR:
  case AIR_CIR_OP_CAST:
  case AIR_CIR_OP_TO_BOOL:
  case AIR_CIR_OP_SELECT:
  case AIR_CIR_OP_ADD:
  case AIR_CIR_OP_SUB:
  case AIR_CIR_OP_MUL:
  case AIR_CIR_OP_SHL:
  case AIR_CIR_OP_SHR:
  case AIR_CIR_OP_AND:
  case AIR_CIR_OP_OR:
  case AIR_CIR_OP_XOR:
  case AIR_CIR_OP_NEG:
  case AIR_CIR_OP_BNOT:
  case AIR_CIR_OP_LNOT:
  case AIR_CIR_OP_PTRADD:
  case AIR_CIR_OP_EQ:
  case AIR_CIR_OP_NE:
  case AIR_CIR_OP_LT:
  case AIR_CIR_OP_LE:
  case AIR_CIR_OP_GT:
  case AIR_CIR_OP_GE:
  case AIR_CIR_OP_BIT_INTRINSIC:
  case AIR_CIR_OP_OVERFLOW:
  case AIR_CIR_OP_X64_CRC32:
  case AIR_CIR_OP_X64_BMI:
  case AIR_CIR_OP_MIN:
  case AIR_CIR_OP_MAX:
  case AIR_CIR_OP_ABS:
  case AIR_CIR_OP_SQRT:
  case AIR_CIR_OP_SQR:
  case AIR_CIR_OP_POW:
  case AIR_CIR_OP_F32_PACK_BITS:
  case AIR_CIR_OP_F32_UNPACK_BITS:
  case AIR_CIR_OP_VA_END:
    /* Pure SSA value operations (no memory, control, or pinned-reg effects). */
    fx.mem_order = AIR_CIR_ORD_NONE;
    break;

  case AIR_CIR_OP_DIV:
  case AIR_CIR_OP_MOD:
    fx.mem_order = AIR_CIR_ORD_NONE;
    if (!air_cir_type_is_fp(n->value_type)) {
      fx.ctrl |= AIR_CIR_CTRL_MAY_TRAP;
      fx.hazard_flags |= AIR_CIR_HAZ_CTRL_BARRIER;
    }
    break;

  case AIR_CIR_OP_VGET:
    fx.mem = AIR_CIR_MEM_READ;
    if (!home || !home->is_private)
      fx.hazard_flags |= AIR_CIR_HAZ_ALIAS_UNKNOWN;
    break;

  case AIR_CIR_OP_VSET:
    fx.mem = AIR_CIR_MEM_WRITE;
    if (!home || !home->is_private)
      fx.hazard_flags |= AIR_CIR_HAZ_ALIAS_UNKNOWN;
    break;

  case AIR_CIR_OP_REG_GET:
    fx.mem_order = AIR_CIR_ORD_NONE;
    if (n->imm < 64u)
      fx.reg.gpr_read |= UINT64_C(1) << n->imm;
    else
      fx.reg.special |= AIR_CIR_REG_OPAQUE;
    fx.hazard_flags |= AIR_CIR_HAZ_REG_BARRIER;
    break;

  case AIR_CIR_OP_REG_SET:
    fx.mem_order = AIR_CIR_ORD_NONE;
    if (n->imm < 64u)
      fx.reg.gpr_write |= UINT64_C(1) << n->imm;
    else
      fx.reg.special |= AIR_CIR_REG_OPAQUE;
    fx.hazard_flags |= AIR_CIR_HAZ_REG_BARRIER;
    break;

  case AIR_CIR_OP_LOAD:
    fx.mem = AIR_CIR_MEM_READ;
    if (st.flags & AIR_CIR_TF_SEG_FS) {
      fx.reg.special |= AIR_CIR_REG_FS_READ;
      fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER | AIR_CIR_HAZ_ALIAS_UNKNOWN;
    } else if (st.flags & AIR_CIR_TF_SEG_GS) {
      fx.reg.special |= AIR_CIR_REG_GS_READ;
      fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER | AIR_CIR_HAZ_ALIAS_UNKNOWN;
    } else if (!home || !home->is_private) {
      fx.hazard_flags |= AIR_CIR_HAZ_ALIAS_UNKNOWN;
    }
    break;

  case AIR_CIR_OP_STORE:
    fx.mem = AIR_CIR_MEM_WRITE;
    if (st.flags & AIR_CIR_TF_SEG_FS) {
      fx.reg.special |= AIR_CIR_REG_FS_WRITE;
      fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER | AIR_CIR_HAZ_ALIAS_UNKNOWN;
    } else if (st.flags & AIR_CIR_TF_SEG_GS) {
      fx.reg.special |= AIR_CIR_REG_GS_WRITE;
      fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER | AIR_CIR_HAZ_ALIAS_UNKNOWN;
    } else if (!home || !home->is_private) {
      fx.hazard_flags |= AIR_CIR_HAZ_ALIAS_UNKNOWN;
    }
    break;

  case AIR_CIR_OP_COPY:
  case AIR_CIR_OP_VA_COPY:
    fx.mem = AIR_CIR_MEM_RMW;
    fx.hazard_flags |= AIR_CIR_HAZ_ALIAS_UNKNOWN;
    break;

  case AIR_CIR_OP_ATOMIC_OP:
    if (ord == AIR_CIR_ORD_NONE)
      ord = AIR_CIR_ORD_SEQ_CST;
    fx.mem_order = ord;
    fx.hazard_flags |= AIR_CIR_HAZ_ATOMIC | AIR_CIR_HAZ_ALIAS_UNKNOWN;
    switch ((AirCirAtomicOp)n->subop) {
    case AIR_CIR_ATOMIC_LOAD:
      fx.mem = AIR_CIR_MEM_READ;
      break;
    case AIR_CIR_ATOMIC_STORE:
      fx.mem = AIR_CIR_MEM_WRITE;
      break;
    case AIR_CIR_ATOMIC_THREAD_FENCE:
      fx.mem = AIR_CIR_MEM_OPAQUE;
      fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER;
      break;
    case AIR_CIR_ATOMIC_SIGNAL_FENCE:
      fx.mem = AIR_CIR_MEM_OPAQUE;
      fx.mem_order = AIR_CIR_ORD_SIGNAL_FENCE;
      fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER;
      break;
    default: /* EXCHANGE, COMPARE, ADD, SUB, AND, OR, XOR */
      fx.mem = AIR_CIR_MEM_RMW;
      fx.reg.flags_write |= AIR_CIR_FLAGS_ALL;
      break;
    }
    break;

  case AIR_CIR_OP_BIT_TEST:
    fx.mem = AIR_CIR_MEM_READ;
    fx.hazard_flags |= AIR_CIR_HAZ_ALIAS_UNKNOWN;
    break;

  case AIR_CIR_OP_BIT_TEST_SET:
  case AIR_CIR_OP_BIT_TEST_RESET:
  case AIR_CIR_OP_BIT_TEST_COMPLEMENT:
    fx.mem = AIR_CIR_MEM_RMW;
    fx.hazard_flags |= AIR_CIR_HAZ_ALIAS_UNKNOWN;
    if (air_cir_mem_order_is_atomic(ord))
      fx.hazard_flags |= AIR_CIR_HAZ_ATOMIC | AIR_CIR_HAZ_MEM_BARRIER;
    break;

  case AIR_CIR_OP_SEG_BASE:
    fx.mem_order = AIR_CIR_ORD_NONE;
    fx.reg.special |= (st.flags & AIR_CIR_TF_SEG_GS) ? AIR_CIR_REG_GS_READ : AIR_CIR_REG_FS_READ;
    fx.hazard_flags |= AIR_CIR_HAZ_REG_BARRIER;
    break;

  case AIR_CIR_OP_ALLOCA:
  case AIR_CIR_OP_VLA_ALLOC:
    fx.mem = AIR_CIR_MEM_ALLOC | AIR_CIR_MEM_STACK;
    fx.reg.special |= AIR_CIR_REG_SP_READ | AIR_CIR_REG_SP_WRITE;
    fx.hazard_flags |= AIR_CIR_HAZ_STACK_BARRIER | AIR_CIR_HAZ_MEM_BARRIER;
    break;

  case AIR_CIR_OP_STACK_SAVE:
    fx.mem = AIR_CIR_MEM_STACK;
    fx.reg.special |= AIR_CIR_REG_SP_READ;
    fx.hazard_flags |= AIR_CIR_HAZ_STACK_BARRIER;
    break;

  case AIR_CIR_OP_STACK_RESTORE:
    fx.mem = AIR_CIR_MEM_STACK;
    fx.reg.special |= AIR_CIR_REG_SP_WRITE;
    fx.hazard_flags |= AIR_CIR_HAZ_STACK_BARRIER | AIR_CIR_HAZ_MEM_BARRIER;
    break;

  case AIR_CIR_OP_FRAME_ADDRESS:
    fx.mem = n->imm ? AIR_CIR_MEM_READ : AIR_CIR_MEM_NONE;
    fx.reg.special |= AIR_CIR_REG_FP_READ;
    fx.hazard_flags |= AIR_CIR_HAZ_REG_BARRIER | AIR_CIR_HAZ_MEM_BARRIER;
    break;

  case AIR_CIR_OP_RETURN_ADDRESS:
    fx.mem = AIR_CIR_MEM_READ;
    fx.reg.special |= AIR_CIR_REG_FP_READ;
    fx.hazard_flags |= AIR_CIR_HAZ_REG_BARRIER | AIR_CIR_HAZ_MEM_BARRIER;
    break;

  case AIR_CIR_OP_VA_START:
  case AIR_CIR_OP_VA_ARG:
    fx.mem = AIR_CIR_MEM_RMW;
    fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER | AIR_CIR_HAZ_ALIAS_UNKNOWN;
    break;

  case AIR_CIR_OP_TLS_ADDR: {
    uint8_t tls_target = a ? a->target : (uint8_t)AIR_CIR_TARGET_X86_64;
    fx.mem = AIR_CIR_MEM_READ;
    fx.ctrl = AIR_CIR_CTRL_CALL;
    fx.reg.gpr_clobber |= cir_call_clobber_gpr(tls_target, n->node_flags);
    fx.reg.flags_write |= AIR_CIR_FLAGS_ALL;
    fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER | AIR_CIR_HAZ_REG_BARRIER;
    break;
  }

  case AIR_CIR_OP_VECTOR_CMP:
  case AIR_CIR_OP_VECTOR_SHR_BYTES:
  case AIR_CIR_OP_VECTOR_BITWISE:
    fx.mem = AIR_CIR_MEM_RMW;
    fx.hazard_flags |= AIR_CIR_HAZ_ALIAS_UNKNOWN;
    break;

  case AIR_CIR_OP_VECTOR_MEM:
    fx.mem = n->b ? AIR_CIR_MEM_WRITE : AIR_CIR_MEM_READ;
    fx.hazard_flags |= AIR_CIR_HAZ_ALIAS_UNKNOWN;
    break;

  case AIR_CIR_OP_VECTOR_SPLAT:
    break;

  /* CIR aggregate operands may still be addresses before promotion. */
  case AIR_CIR_OP_VECTOR_LANE:
  case AIR_CIR_OP_VECTOR_BLENDV:
  case AIR_CIR_OP_VECTOR_MOVEMASK:
    fx.mem = AIR_CIR_MEM_READ;
    fx.hazard_flags |= AIR_CIR_HAZ_ALIAS_UNKNOWN;
    break;

  case AIR_CIR_OP_VECTOR_MOVNTDQ:
    fx.mem = AIR_CIR_MEM_WRITE;
    fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER | AIR_CIR_HAZ_ALIAS_UNKNOWN;
    break;

  case AIR_CIR_OP_CALL: {
    const AirCirCallDesc *cd =
        (a && n->aux_index > 0 && n->aux_index <= a->ncalls)
            ? &a->calls[n->aux_index - 1u] : NULL;
    uint16_t cflags = cd ? cd->flags : n->node_flags;
    fx.ctrl = AIR_CIR_CTRL_CALL;
    if (cflags & AIR_CIR_CALL_RETURNS_TWICE)
      fx.ctrl |= AIR_CIR_CTRL_RETURNS_TWICE;
    uint8_t target = a ? a->target : (uint8_t)AIR_CIR_TARGET_X86_64;
    fx.reg.gpr_clobber |= cir_call_clobber_gpr(target, cflags);
    fx.reg.fpr_clobber = cir_call_clobber_fpr(target);
    fx.reg.flags_write = AIR_CIR_FLAGS_ALL;
    if (cflags & AIR_CIR_CALL_PURE) {
      fx.mem = AIR_CIR_MEM_READ;
    } else {
      fx.mem = AIR_CIR_MEM_RMW | AIR_CIR_MEM_OPAQUE;
      fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER | AIR_CIR_HAZ_ALIAS_UNKNOWN;
    }
    fx.hazard_flags |= AIR_CIR_HAZ_CTRL_BARRIER | AIR_CIR_HAZ_REG_BARRIER;
    break;
  }

  case AIR_CIR_OP_GNU_SETJMP:
    fx.mem = AIR_CIR_MEM_RMW | AIR_CIR_MEM_OPAQUE;
    fx.ctrl = AIR_CIR_CTRL_CALL | AIR_CIR_CTRL_RETURNS_TWICE;
    fx.reg.gpr_clobber = AIR_CIR_REG_MASK_ALL;
    fx.reg.fpr_clobber = UINT32_MAX;
    fx.reg.flags_write = AIR_CIR_FLAGS_ALL;
    fx.reg.special |= AIR_CIR_REG_SP_READ | AIR_CIR_REG_FP_READ | AIR_CIR_REG_OPAQUE;
    fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER | AIR_CIR_HAZ_CTRL_BARRIER |
                       AIR_CIR_HAZ_REG_BARRIER | AIR_CIR_HAZ_ALIAS_UNKNOWN;
    break;

  case AIR_CIR_OP_GNU_LONGJMP:
    fx.mem = AIR_CIR_MEM_READ | AIR_CIR_MEM_OPAQUE;
    fx.ctrl = AIR_CIR_CTRL_NORETURN | AIR_CIR_CTRL_OPAQUE;
    fx.reg.special |= AIR_CIR_REG_SP_WRITE | AIR_CIR_REG_OPAQUE;
    fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER | AIR_CIR_HAZ_CTRL_BARRIER |
                       AIR_CIR_HAZ_REG_BARRIER;
    break;

  case AIR_CIR_OP_ASM: {
    const AirCirAsmDesc *ad =
        (a && n->aux_index > 0 && n->aux_index <= a->nasms)
            ? &a->asms[n->aux_index - 1u] : NULL;
    if (ad && ad->is_extended) {
      fx.mem_order = ad->is_volatile ? AIR_CIR_ORD_VOLATILE : AIR_CIR_ORD_NONE;
      fx.reg.gpr_clobber = ad->clobber_gpr_mask;
      fx.reg.fpr_clobber = ad->clobber_fpr_mask;
      if (ad->clobbers_flags)
        fx.reg.flags_write = AIR_CIR_FLAGS_ALL;
      if (ad->clobbers_memory) {
        fx.mem = AIR_CIR_MEM_RMW | AIR_CIR_MEM_OPAQUE;
        fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER | AIR_CIR_HAZ_ALIAS_UNKNOWN;
      }
      if (ad->is_volatile)
        fx.hazard_flags |= AIR_CIR_HAZ_VOLATILE | AIR_CIR_HAZ_CTRL_BARRIER;
      fx.hazard_flags |= AIR_CIR_HAZ_REG_BARRIER;
    } else {
      /* Legacy / opaque asm: conservative full barrier. */
      fx.mem = AIR_CIR_MEM_RMW | AIR_CIR_MEM_OPAQUE;
      fx.mem_order = AIR_CIR_ORD_VOLATILE;
      fx.ctrl = AIR_CIR_CTRL_OPAQUE;
      fx.reg.gpr_clobber = AIR_CIR_REG_MASK_ALL;
      fx.reg.fpr_clobber = UINT32_MAX;
      fx.reg.flags_write = AIR_CIR_FLAGS_ALL;
      fx.reg.special = AIR_CIR_REG_OPAQUE;
      fx.hazard_flags |= AIR_CIR_HAZ_VOLATILE | AIR_CIR_HAZ_MEM_BARRIER |
                         AIR_CIR_HAZ_CTRL_BARRIER | AIR_CIR_HAZ_REG_BARRIER |
                         AIR_CIR_HAZ_ALIAS_UNKNOWN;
    }
    break;
  }

  case AIR_CIR_OP_RAW_BYTES:
    fx.mem = AIR_CIR_MEM_RMW | AIR_CIR_MEM_OPAQUE;
    fx.mem_order = AIR_CIR_ORD_VOLATILE;
    fx.ctrl = AIR_CIR_CTRL_OPAQUE;
    fx.reg.gpr_clobber = AIR_CIR_REG_MASK_ALL;
    fx.reg.fpr_clobber = UINT32_MAX;
    fx.reg.flags_write = AIR_CIR_FLAGS_ALL;
    fx.reg.special = AIR_CIR_REG_OPAQUE;
    fx.hazard_flags |= AIR_CIR_HAZ_VOLATILE | AIR_CIR_HAZ_MEM_BARRIER |
                       AIR_CIR_HAZ_CTRL_BARRIER | AIR_CIR_HAZ_REG_BARRIER |
                       AIR_CIR_HAZ_ALIAS_UNKNOWN;
    break;

  case AIR_CIR_OP_PREFETCH:
    /* No architectural memory, control or register-clobber effect. */
    break;

  case AIR_CIR_OP_X64_PAUSE:
    fx.mem = AIR_CIR_MEM_OPAQUE;
    fx.mem_order = AIR_CIR_ORD_VOLATILE;
    fx.hazard_flags |= AIR_CIR_HAZ_VOLATILE | AIR_CIR_HAZ_MEM_BARRIER;
    break;

  case AIR_CIR_OP_LABEL_MARK:
    fx.ctrl = AIR_CIR_CTRL_OPAQUE;
    fx.hazard_flags |= AIR_CIR_HAZ_CTRL_BARRIER | AIR_CIR_HAZ_MEM_BARRIER;
    break;

  case AIR_CIR_OP_BOUNDS_CHECK:
    fx.ctrl = AIR_CIR_CTRL_MAY_TRAP;
    fx.hazard_flags |= AIR_CIR_HAZ_CTRL_BARRIER;
    break;

  case AIR_CIR_OP_SUB_CALL:
  case AIR_CIR_OP_SUB_PROLOG:
  case AIR_CIR_OP_SUB_RET:
    fx.ctrl = AIR_CIR_CTRL_OPAQUE;
    fx.hazard_flags |= AIR_CIR_HAZ_CTRL_BARRIER;
    break;

  case AIR_CIR_OP_JUMP:
    fx.ctrl = AIR_CIR_CTRL_JUMP;
    fx.hazard_flags |= AIR_CIR_HAZ_CTRL_BARRIER;
    break;
  case AIR_CIR_OP_BRANCH:
    fx.ctrl = AIR_CIR_CTRL_BRANCH;
    fx.hazard_flags |= AIR_CIR_HAZ_CTRL_BARRIER;
    break;
  case AIR_CIR_OP_RETURN:
    fx.ctrl = AIR_CIR_CTRL_RETURN;
    fx.hazard_flags |= AIR_CIR_HAZ_CTRL_BARRIER;
    break;
  case AIR_CIR_OP_UNREACHABLE:
    fx.ctrl = AIR_CIR_CTRL_NORETURN | AIR_CIR_CTRL_MAY_TRAP;
    fx.hazard_flags |= AIR_CIR_HAZ_CTRL_BARRIER;
    break;
  case AIR_CIR_OP_INDIRECT_JUMP:
    fx.ctrl = AIR_CIR_CTRL_INDIRECT_JUMP;
    fx.hazard_flags |= AIR_CIR_HAZ_CTRL_BARRIER;
    break;
  case AIR_CIR_OP_SWITCH:
    fx.ctrl = AIR_CIR_CTRL_SWITCH;
    fx.hazard_flags |= AIR_CIR_HAZ_CTRL_BARRIER;
    break;

  default:
    fx.mem = AIR_CIR_MEM_OPAQUE;
    fx.ctrl = AIR_CIR_CTRL_OPAQUE;
    fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER | AIR_CIR_HAZ_CTRL_BARRIER |
                       AIR_CIR_HAZ_ALIAS_UNKNOWN;
    break;
  }

  /* Apply memory-ordering hazard flags uniformly. */
  if (fx.mem_order == AIR_CIR_ORD_VOLATILE || (st.flags & AIR_CIR_TF_VOLATILE))
    fx.hazard_flags |= AIR_CIR_HAZ_VOLATILE;
  if (air_cir_mem_order_is_atomic(fx.mem_order) || (st.flags & AIR_CIR_TF_ATOMIC)) {
    fx.hazard_flags |= AIR_CIR_HAZ_ATOMIC;
    if (fx.mem_order == AIR_CIR_ORD_ACQ_REL ||
        fx.mem_order == AIR_CIR_ORD_SEQ_CST ||
        fx.mem_order == AIR_CIR_ORD_SIGNAL_FENCE)
      fx.hazard_flags |= AIR_CIR_HAZ_MEM_BARRIER;
  }

  return fx;
}

void air_cir_refresh_node_effects(const AirCirArena *a, AirCirNode *n) {
  if (!n)
    return;
  AirCirEffects fx = air_cir_compute_effects(a, n);
  n->mem_effect = fx.mem;
  n->mem_order = fx.mem_order;
  n->ctrl_effect = fx.ctrl;
  n->hazard_flags = fx.hazard_flags;
}

/* ---- Data-hazard analyzer ---- */
static bool cir_hazard_push(AirCirArena *a, AirCirHazardEdge e) {
  /* Deduplicate/merge if the exact (from, to) edge is already at the tail. */
  if (a->nhazards > 0) {
    AirCirHazardEdge *last = &a->hazards[a->nhazards - 1u];
    if (last->from == e.from && last->to == e.to) {
      last->kinds |= e.kinds;
      if (e.min_order > last->min_order)
        last->min_order = e.min_order;
      if (e.alias_kind > last->alias_kind)
        last->alias_kind = e.alias_kind;
      return true;
    }
  }
  AirCirHazardEdge *p = (AirCirHazardEdge *)cir_grow_vec(
      a->hazards, &a->hazard_cap, a->nhazards + 1u, sizeof(*p));
  if (!p)
    return false;
  a->hazards = p;
  a->hazards[a->nhazards++] = e;
  return true;
}

static bool cir_node_uses_value(const AirCirArena *a, const AirCirNode *n, int32_t target) {
  if (target <= 0)
    return false;
  if (n->a == target || n->b == target || n->c == target)
    return true;
  if ((n->op == AIR_CIR_OP_CALL || n->op == AIR_CIR_OP_OVERFLOW) &&
      n->aux_index > 0 && n->aux_index <= a->ncalls) {
    const AirCirCallDesc *cd = &a->calls[n->aux_index - 1u];
    for (uint32_t i = 0; i < cd->nargs; ++i) {
      if ((int32_t)a->call_args[cd->arg_start + i] == target)
        return true;
    }
  }
  return false;
}

static bool cir_is_mem_op(const AirCirEffects *fx) {
  return fx->mem != AIR_CIR_MEM_NONE;
}

static bool cir_is_mem_read(const AirCirEffects *fx) {
  return (fx->mem & (AIR_CIR_MEM_READ | AIR_CIR_MEM_OPAQUE)) != 0;
}

static bool cir_is_mem_write(const AirCirEffects *fx) {
  return (fx->mem & (AIR_CIR_MEM_WRITE | AIR_CIR_MEM_ALLOC | AIR_CIR_MEM_OPAQUE)) != 0;
}

static bool cir_is_acquire_order(uint8_t ord) {
  return ord == AIR_CIR_ORD_CONSUME || ord == AIR_CIR_ORD_ACQUIRE ||
         ord == AIR_CIR_ORD_ACQ_REL || ord == AIR_CIR_ORD_SEQ_CST ||
         ord == AIR_CIR_ORD_SIGNAL_FENCE;
}

static bool cir_is_release_order(uint8_t ord) {
  return ord == AIR_CIR_ORD_RELEASE || ord == AIR_CIR_ORD_ACQ_REL ||
         ord == AIR_CIR_ORD_SEQ_CST || ord == AIR_CIR_ORD_SIGNAL_FENCE;
}

static AirCirAliasKind cir_mem_alias(const AirCirArena *a,
                                     const AirCirNode *u, const AirCirEffects *fu,
                                     const AirCirNode *v, const AirCirEffects *fv) {
  if (!cir_is_mem_op(fu) || !cir_is_mem_op(fv))
    return AIR_CIR_ALIAS_NONE;
  if ((fu->mem & AIR_CIR_MEM_OPAQUE) || (fv->mem & AIR_CIR_MEM_OPAQUE))
    return AIR_CIR_ALIAS_BARRIER;
  const AirCirStorageHome *hu = cir_node_home(a, u);
  const AirCirStorageHome *hv = cir_node_home(a, v);
  if (hu && hv) {
    if (hu->id == hv->id)
      return AIR_CIR_ALIAS_EXACT_HOME;
    /* Two distinct homes that are both proven private (or one private frame
     * home vs another known distinct home) cannot alias. */
    if (hu->is_private || hv->is_private)
      return AIR_CIR_ALIAS_NONE;
  }
  /* One side is a proven non-escaping private frame/virtual home and the other
   * is an ordinary non-opaque pointer access: they cannot alias. */
  if ((hu && hu->is_private && !(fv->hazard_flags & AIR_CIR_HAZ_MEM_BARRIER)) ||
      (hv && hv->is_private && !(fu->hazard_flags & AIR_CIR_HAZ_MEM_BARRIER)))
    return AIR_CIR_ALIAS_NONE;
  return AIR_CIR_ALIAS_MAY;
}

/* Cheap per-node summary used to reject the overwhelming majority of
 * (i,j) pairs before the full hazard test.  Every set bit is conservative:
 * a real interaction always survives into the slow path. */
typedef struct {
  uint8_t mem;      /* any memory effect */
  uint8_t mw;       /* memory write/alloc/opaque: read-read pairs cannot hazard */
  uint8_t special;  /* volatile/atomic/barrier/opaque/ctrl: use the slow path */
  uint64_t r, w;    /* physical register read / write masks (banks OR-ed) */
} HazClass;

static bool cir_analyze_range(AirCirArena *a, int32_t start_pos, int32_t end_pos) {
  int32_t count = end_pos - start_pos + 1;
  if (count <= 1)
    return true;
  AirCirEffects *fxs = (AirCirEffects *)malloc((size_t)count * sizeof(*fxs));
  HazClass *cls = (HazClass *)calloc((size_t)count, sizeof(*cls));
  if (!fxs || !cls) {
    free(fxs);
    free(cls);
    return false;
  }
  for (int32_t i = 0; i < count; ++i) {
    AirCirNode *n = air_cir_node(a, a->order[start_pos + i]);
    fxs[i] = air_cir_compute_effects(a, n);
    n->mem_effect = fxs[i].mem;
    n->mem_order = fxs[i].mem_order;
    n->ctrl_effect = fxs[i].ctrl;
    n->hazard_flags = fxs[i].hazard_flags;
    HazClass *hc = &cls[i];
    hc->mem = fxs[i].mem != AIR_CIR_MEM_NONE;
    hc->mw = hc->mem && cir_is_mem_write(&fxs[i]);
    hc->special = (fxs[i].hazard_flags &
                   (AIR_CIR_HAZ_VOLATILE | AIR_CIR_HAZ_ATOMIC |
                    AIR_CIR_HAZ_MEM_BARRIER | AIR_CIR_HAZ_CTRL_BARRIER |
                    AIR_CIR_HAZ_STACK_BARRIER | AIR_CIR_HAZ_REG_BARRIER)) != 0 ||
                  fxs[i].reg.special != 0 || cir_is_acquire_order(fxs[i].mem_order) ||
                  cir_is_release_order(fxs[i].mem_order) ||
                  (fxs[i].mem & AIR_CIR_MEM_OPAQUE) != 0;
    /* Bank bit positions may overlap: false positives only cost a slow-path
     * test, false negatives are impossible for a true overlap. */
    hc->r = fxs[i].reg.gpr_read | ((uint64_t)fxs[i].reg.fpr_read << 32) |
            ((uint64_t)fxs[i].reg.flags_read << 16);
    hc->w = (fxs[i].reg.gpr_write | fxs[i].reg.gpr_clobber) |
            ((uint64_t)fxs[i].reg.fpr_write << 32) |
            ((uint64_t)fxs[i].reg.flags_write << 16);
  }

  bool ok = true;
  for (int32_t i = 0; i < count && ok; ++i) {
    int32_t uid = a->order[start_pos + i];
    AirCirNode *u = air_cir_node(a, uid);
    const AirCirEffects *fu = &fxs[i];

    for (int32_t j = i + 1; j < count; ++j) {
      int32_t vid = a->order[start_pos + j];
      AirCirNode *v = air_cir_node(a, vid);
      const AirCirEffects *fv = &fxs[j];

      /* Fast reject: no memory pair, no barrier/volatile/atomic/opaque
       * participant, no physical-register overlap and no SSA use means no
       * hazard edge can be produced by any of the rules below. */
      const HazClass *cu = &cls[i], *cv = &cls[j];
      if (!(cu->mem && cv->mem && (cu->mw || cv->mw)) &&
          !cu->special && !cv->special &&
          !((cu->w & cv->r) | (cu->r & cv->w)) &&
          !cir_node_uses_value(a, v, uid))
        continue;

      uint16_t kinds = AIR_CIR_DEP_NONE;
      uint8_t min_ord = AIR_CIR_ORD_NONE;
      uint8_t alias = AIR_CIR_ALIAS_NONE;

      /* 1. SSA RAW dataflow hazard */
      if (cir_node_uses_value(a, v, uid)) {
        kinds |= AIR_CIR_DEP_SSA_RAW;
        alias = AIR_CIR_ALIAS_SSA;
      }

      /* 2. Memory / storage-home RAW, WAR, WAW */
      AirCirAliasKind ma = cir_mem_alias(a, u, fu, v, fv);
      if (ma != AIR_CIR_ALIAS_NONE) {
        bool uw = cir_is_mem_write(fu), ur = cir_is_mem_read(fu);
        bool vw = cir_is_mem_write(fv), vr = cir_is_mem_read(fv);
        if (uw && vr) kinds |= AIR_CIR_DEP_MEM_RAW;
        if (ur && vw) kinds |= AIR_CIR_DEP_MEM_WAR;
        if (uw && vw) kinds |= AIR_CIR_DEP_MEM_WAW;
        if (kinds & (AIR_CIR_DEP_MEM_RAW | AIR_CIR_DEP_MEM_WAR | AIR_CIR_DEP_MEM_WAW)) {
          if (ma > alias) alias = (uint8_t)ma;
          if (fu->mem_order > min_ord) min_ord = fu->mem_order;
          if (fv->mem_order > min_ord) min_ord = fv->mem_order;
        }
      }

      /* 3. Volatile serialization: volatiles never reorder across each other or barriers. */
      bool u_vol = (fu->hazard_flags & AIR_CIR_HAZ_VOLATILE) != 0;
      bool v_vol = (fv->hazard_flags & AIR_CIR_HAZ_VOLATILE) != 0;
      bool u_mbar = (fu->hazard_flags & AIR_CIR_HAZ_MEM_BARRIER) != 0;
      bool v_mbar = (fv->hazard_flags & AIR_CIR_HAZ_MEM_BARRIER) != 0;
      if ((u_vol && (v_vol || v_mbar)) || (v_vol && u_mbar)) {
        kinds |= AIR_CIR_DEP_VOLATILE;
        if (AIR_CIR_ORD_VOLATILE > min_ord) min_ord = AIR_CIR_ORD_VOLATILE;
        if (alias == AIR_CIR_ALIAS_NONE) alias = AIR_CIR_ALIAS_BARRIER;
      }

      /* 4. Atomic ordering constraints (acquire prevents hoisting; release prevents sinking;
       *    acq_rel / seq_cst / fences constrain both directions). */
      if (cir_is_acquire_order(fu->mem_order) &&
          (cir_is_mem_op(fv) || v_vol || v_mbar)) {
        kinds |= AIR_CIR_DEP_ATOMIC;
        if (fu->mem_order > min_ord) min_ord = fu->mem_order;
        if (alias == AIR_CIR_ALIAS_NONE) alias = AIR_CIR_ALIAS_BARRIER;
      }
      if (cir_is_release_order(fv->mem_order) &&
          (cir_is_mem_op(fu) || u_vol || u_mbar)) {
        kinds |= AIR_CIR_DEP_ATOMIC;
        if (fv->mem_order > min_ord) min_ord = fv->mem_order;
        if (alias == AIR_CIR_ALIAS_NONE) alias = AIR_CIR_ALIAS_BARRIER;
      }

      /* 5. General memory / stack barriers */
      if ((u_mbar && (cir_is_mem_op(fv) || v_mbar)) ||
          (v_mbar && (cir_is_mem_op(fu) || u_mbar))) {
        kinds |= AIR_CIR_DEP_BARRIER;
        if (fu->mem_order > min_ord) min_ord = fu->mem_order;
        if (fv->mem_order > min_ord) min_ord = fv->mem_order;
        if (alias == AIR_CIR_ALIAS_NONE) alias = AIR_CIR_ALIAS_BARRIER;
      }
      if ((fu->hazard_flags & AIR_CIR_HAZ_STACK_BARRIER) &&
          (fv->hazard_flags & AIR_CIR_HAZ_STACK_BARRIER)) {
        kinds |= AIR_CIR_DEP_BARRIER;
        if (alias == AIR_CIR_ALIAS_NONE) alias = AIR_CIR_ALIAS_BARRIER;
      }

      /* 6. Physical register & status-flag RAW/WAR/WAW hazards */
      uint64_t ugw = fu->reg.gpr_write | fu->reg.gpr_clobber;
      uint64_t vgw = fv->reg.gpr_write | fv->reg.gpr_clobber;
      uint32_t ufw = fu->reg.fpr_write | fu->reg.fpr_clobber;
      uint32_t vfw = fv->reg.fpr_write | fv->reg.fpr_clobber;
      bool r_raw = ((ugw & fv->reg.gpr_read) != 0) ||
                   ((ufw & fv->reg.fpr_read) != 0) ||
                   ((fu->reg.flags_write & fv->reg.flags_read) != 0);
      bool r_war = ((fu->reg.gpr_read & vgw) != 0) ||
                   ((fu->reg.fpr_read & vfw) != 0) ||
                   ((fu->reg.flags_read & fv->reg.flags_write) != 0);
      bool r_waw = ((ugw & vgw) != 0) || ((ufw & vfw) != 0) ||
                   ((fu->reg.flags_write & fv->reg.flags_write) != 0);
      if (r_raw) kinds |= AIR_CIR_DEP_REG_RAW;
      if (r_war) kinds |= AIR_CIR_DEP_REG_WAR;
      if (r_waw) kinds |= AIR_CIR_DEP_REG_WAW;
      if ((r_raw || r_war || r_waw) && alias == AIR_CIR_ALIAS_NONE)
        alias = AIR_CIR_ALIAS_REG;
      if (((fu->reg.special & AIR_CIR_REG_OPAQUE) && (fv->hazard_flags & AIR_CIR_HAZ_REG_BARRIER)) ||
          ((fv->reg.special & AIR_CIR_REG_OPAQUE) && (fu->hazard_flags & AIR_CIR_HAZ_REG_BARRIER))) {
        kinds |= AIR_CIR_DEP_BARRIER;
        if (alias == AIR_CIR_ALIAS_NONE) alias = AIR_CIR_ALIAS_BARRIER;
      }

      /* 7. Control & trap ordering */
      bool u_ctrl = (fu->hazard_flags & AIR_CIR_HAZ_CTRL_BARRIER) != 0;
      bool v_ctrl = (fv->hazard_flags & AIR_CIR_HAZ_CTRL_BARRIER) != 0;
      if ((u_ctrl && (v_ctrl || cir_is_mem_write(fv) || v_vol)) ||
          (v_ctrl && (cir_is_mem_write(fu) || u_vol || u_mbar))) {
        kinds |= AIR_CIR_DEP_CTRL;
        if (alias == AIR_CIR_ALIAS_NONE) alias = AIR_CIR_ALIAS_BARRIER;
      }

      if (kinds != AIR_CIR_DEP_NONE) {
        if (!cir_hazard_push(a, (AirCirHazardEdge){
                .from = (uint32_t)uid,
                .to = (uint32_t)vid,
                .kinds = kinds,
                .min_order = min_ord,
                .alias_kind = alias})) {
          ok = false;
          break;
        }
        if (kinds & (AIR_CIR_DEP_SSA_RAW | AIR_CIR_DEP_MEM_RAW | AIR_CIR_DEP_REG_RAW)) {
          u->hazard_flags |= AIR_CIR_HAZ_HAS_RAW;
          v->hazard_flags |= AIR_CIR_HAZ_HAS_RAW;
        }
        if (kinds & (AIR_CIR_DEP_MEM_WAR | AIR_CIR_DEP_REG_WAR)) {
          u->hazard_flags |= AIR_CIR_HAZ_HAS_WAR;
          v->hazard_flags |= AIR_CIR_HAZ_HAS_WAR;
        }
        if (kinds & (AIR_CIR_DEP_MEM_WAW | AIR_CIR_DEP_REG_WAW)) {
          u->hazard_flags |= AIR_CIR_HAZ_HAS_WAW;
          v->hazard_flags |= AIR_CIR_HAZ_HAS_WAW;
        }
      }
    }
  }

  free(fxs);
  free(cls);
  return ok;
}

bool air_cir_analyze_hazards(AirCirArena *a) {
  if (!a || !a->chunk || a->nchunk == 0)
    return false;
  if (a->order_dirty)
    air_cir_rebuild_order(a);
  a->nhazards = 0;
  a->hazards_valid = 0;
  a->hazards_by_block = 0;

  if (a->n_order <= 1) {
    a->hazards_valid = 1;
    return true;
  }

  /* Partition dense order[] into contiguous block runs (handles both explicit
   * blocks and flat block==0 arenas). */
  int32_t pos = 1;
  while (pos < a->n_order) {
    uint32_t blk = air_cir_node(a, a->order[pos])->block;
    int32_t end = pos;
    while (end + 1 < a->n_order && air_cir_node(a, a->order[end + 1])->block == blk)
      ++end;
    uint32_t first = a->nhazards;
    if (!cir_analyze_range(a, pos, end))
      return false;
    if (blk >= 1 && blk <= a->nblocks) {
      a->blocks[blk - 1u].hazard_first = first;
      a->blocks[blk - 1u].hazard_count = a->nhazards - first;
    }
    pos = end + 1;
  }

  a->hazards_by_block = 1;
  a->hazards_valid = 1;
  return true;
}

bool air_cir_build_hazard_masks64(const AirCirArena *a, uint32_t block_id,
                                  AirCirHazardMasks64 *out) {
  if (!a || !out || !a->hazards_valid)
    return false;
  memset(out, 0, sizeof(*out));
  int32_t start = 0, end = 0;
  if (block_id == 0) {
    if (a->n_order <= 1)
      return true;
    start = 1;
    end = a->n_order - 1;
  } else {
    if (block_id > a->nblocks)
      return false;
    const AirCirBlock *b = &a->blocks[block_id - 1u];
    if (b->first_order == 0)
      return true;
    start = (int32_t)b->first_order;
    end = (int32_t)b->last_order;
  }
  int32_t cnt = end - start + 1;
  if (cnt <= 0 || cnt > AIR_CIR_HAZARD_MASK_MAX)
    return false;
  out->count = (uint8_t)cnt;
  for (int32_t i = 0; i < cnt; ++i)
    out->node_ids[i] = (uint32_t)a->order[start + i];

  for (uint32_t e = 0; e < a->nhazards; ++e) {
    const AirCirHazardEdge *h = &a->hazards[e];
    int32_t ui = -1, vi = -1;
    for (int32_t i = 0; i < cnt; ++i) {
      if (out->node_ids[i] == h->from) ui = i;
      if (out->node_ids[i] == h->to) vi = i;
    }
    if (ui < 0 || vi < 0)
      continue;
    uint64_t ubit = UINT64_C(1) << (unsigned)ui;
    uint64_t vbit = UINT64_C(1) << (unsigned)vi;
    out->preds[vi] |= ubit;
    out->succs[ui] |= vbit;
    if (h->kinds & (AIR_CIR_DEP_SSA_RAW | AIR_CIR_DEP_MEM_RAW | AIR_CIR_DEP_REG_RAW))
      out->raw[vi] |= ubit;
    if (h->kinds & (AIR_CIR_DEP_MEM_WAR | AIR_CIR_DEP_REG_WAR))
      out->war[vi] |= ubit;
    if (h->kinds & (AIR_CIR_DEP_MEM_WAW | AIR_CIR_DEP_REG_WAW))
      out->waw[vi] |= ubit;
    if (h->kinds & (AIR_CIR_DEP_VOLATILE | AIR_CIR_DEP_ATOMIC | AIR_CIR_DEP_BARRIER | AIR_CIR_DEP_CTRL))
      out->barrier[vi] |= ubit;
  }
  return true;
}

void air_cir_hazard_certificate_dispose(AirCirHazardCertificate *c) {
  if (!c)
    return;
  free(c->preds);
  free(c->reach);
  free(c->air_ids);
  free(c->air_fps);
  memset(c, 0, sizeof(*c));
}

bool air_cir_build_hazard_certificate(const AirCirArena *a, uint32_t block_id,
                                      const int32_t *cir_to_air,
                                      const AirFunction *air,
                                      AirCirHazardCertificate *out) {
  if (!a || !out || !a->hazards_valid)
    return false;
  memset(out, 0, sizeof(*out));
  if (block_id == 0 || block_id > a->nblocks)
    return false;
  const AirCirBlock *blk = &a->blocks[block_id - 1u];
  if (blk->first_order == 0 || blk->last_order < blk->first_order)
    return false;
  uint32_t count = blk->last_order - blk->first_order + 1u;
  if (count > AIR_CERT_MAX_NODES)
    return false;
  uint32_t words = air_cert_words(count);
  /* Both matrices have count rows of words uint64_t cells. Check their
   * shared size before calculating the flattened allocation count. */
  if (!words || (size_t)count > SIZE_MAX / sizeof(*out->preds) / words)
    return false;
  size_t matrix_words = (size_t)count * words;
  out->preds = calloc(matrix_words, sizeof(*out->preds));
  out->reach = calloc(matrix_words, sizeof(*out->reach));
  out->air_ids = malloc((size_t)count * sizeof(*out->air_ids));
  out->air_fps = calloc(count, sizeof(*out->air_fps));
  if (!out->preds || !out->reach || !out->air_ids || !out->air_fps) {
    air_cir_hazard_certificate_dispose(out);
    return false;
  }
  out->count = count;

  /* CIR node id -> slot inside this block. */
  int32_t *slot = malloc(((size_t)a->n + 1u) * sizeof(*slot));
  if (!slot) {
    air_cir_hazard_certificate_dispose(out);
    return false;
  }
  for (int32_t i = 0; i <= a->n; ++i)
    slot[i] = -1;
  for (uint32_t i = 0; i < count; ++i) {
    int32_t id = a->order[blk->first_order + i];
    slot[id] = (int32_t)i;
    int32_t air_id = cir_to_air ? cir_to_air[id] : -1;
    out->air_ids[i] = air_id >= 0 ? (uint32_t)air_id : UINT32_MAX;
    if (air_id >= 0 && air && (unsigned)air_id < air->nv)
      out->air_fps[i] = air_value_fingerprint(&air->v[air_id]);
  }
  uint32_t hfirst = 0, hcount = a->nhazards;
  if (a->hazards_by_block) {
    hfirst = blk->hazard_first;
    hcount = blk->hazard_count;
    if (hfirst > a->nhazards || hcount > a->nhazards - hfirst) {
      hfirst = 0;
      hcount = a->nhazards;
    }
  }
  for (uint32_t e = hfirst; e < hfirst + hcount; ++e) {
    uint32_t from = a->hazards[e].from, to = a->hazards[e].to;
    if (from > (uint32_t)a->n || to > (uint32_t)a->n)
      continue;
    int32_t sf = slot[from], st = slot[to];
    if (sf >= 0 && st >= 0)
      out->preds[(size_t)st * words + (uint32_t)sf / 64u] |=
          UINT64_C(1) << ((uint32_t)sf % 64u);
  }
  free(slot);

  /* Transitive closure in execution order: predecessors always have a lower
   * slot, so one forward pass over the direct edges is complete. */
  for (uint32_t i = 0; i < count; ++i) {
    uint64_t *row = &out->reach[(size_t)i * words];
    memcpy(row, &out->preds[(size_t)i * words], (size_t)words * sizeof(*row));
    for (uint32_t w = 0; w < words; ++w) {
      uint64_t m = out->preds[(size_t)i * words + w];
      while (m) {
        uint32_t p = w * 64u + (uint32_t)__builtin_ctzll(m);
        m &= m - 1;
        const uint64_t *prow = &out->reach[(size_t)p * words];
        for (uint32_t q = 0; q < words; ++q)
          row[q] |= prow[q];
      }
    }
  }
  return true;
}

uint16_t air_cir_direct_hazard_kinds(const AirCirArena *a, int32_t from_id, int32_t to_id) {
  if (!a || !a->hazards_valid || from_id <= 0 || to_id <= 0)
    return AIR_CIR_DEP_NONE;
  uint16_t kinds = AIR_CIR_DEP_NONE;
  for (uint32_t i = 0; i < a->nhazards; ++i) {
    if (a->hazards[i].from == (uint32_t)from_id && a->hazards[i].to == (uint32_t)to_id)
      kinds |= a->hazards[i].kinds;
  }
  return kinds;
}

bool air_cir_may_reorder(const AirCirArena *a, int32_t earlier_id, int32_t later_id) {
  if (!a || !a->hazards_valid || earlier_id <= 0 || earlier_id > a->n ||
      later_id <= 0 || later_id > a->n || earlier_id == later_id)
    return false;
  const AirCirNode *eu = air_cir_node(a, earlier_id);
  const AirCirNode *lv = air_cir_node(a, later_id);
  if (eu->block != lv->block || eu->order_pos < 0 || lv->order_pos < 0)
    return false;
  if (eu->order_pos > lv->order_pos) {
    int32_t tmp = earlier_id;
    earlier_id = later_id;
    later_id = tmp;
    const AirCirNode *tn = eu;
    eu = lv;
    lv = tn;
  }
  /* BFS/reachability in topological order from earlier_id to later_id. */
  int32_t span = lv->order_pos - eu->order_pos + 1;
  uint8_t *reach = (uint8_t *)calloc((size_t)span, 1u);
  if (!reach)
    return false;
  reach[0] = 1;
  for (int32_t d = 0; d < span; ++d) {
    if (!reach[d])
      continue;
    uint32_t cur = (uint32_t)a->order[eu->order_pos + d];
    for (uint32_t e = 0; e < a->nhazards; ++e) {
      if (a->hazards[e].from != cur)
        continue;
      int32_t to_pos = air_cir_node(a, (int32_t)a->hazards[e].to)->order_pos;
      if (to_pos >= eu->order_pos && to_pos <= lv->order_pos) {
        reach[to_pos - eu->order_pos] = 1;
        if (to_pos == lv->order_pos) {
          free(reach);
          return false;
        }
      }
    }
  }
  bool indep = !reach[span - 1];
  free(reach);
  return indep;
}

/* ---- Verifier ---- */
static bool cir_fail(AirCirVerifyError *err, int32_t idx, uint32_t blk, const char *msg) {
  if (err)
    *err = (AirCirVerifyError){.node_idx = idx, .block_id = blk, .message = msg};
  return false;
}

bool air_cir_validate(const AirCirArena *a, AirCirVerifyError *err) {
  if (!a || !a->chunk || a->nchunk <= 0 || !a->order)
    return cir_fail(err, 0, 0, "uninitialized CIR arena");
  if (a->n < 0 || a->n >= a->cap)
    return cir_fail(err, a->n, 0, "node count out of chunk capacity");
  if (a->n_order < 1 || a->n_order > a->order_cap || a->order[0] != AIR_CIR_HEAD)
    return cir_fail(err, 0, 0, "corrupt execution-order sentinel");

  uint8_t *defined = (uint8_t *)calloc((size_t)a->n + 1u, 1u);
  if (!defined)
    return cir_fail(err, 0, 0, "out of memory during CIR validation");

  uint32_t prev_block = 0;
  bool block_terminated = false;
  for (int32_t pos = 1; pos < a->n_order; ++pos) {
    int32_t id = a->order[pos];
    if (id <= 0 || id > a->n) {
      free(defined);
      return cir_fail(err, id, 0, "execution-order entry out of bounds");
    }
    const AirCirNode *n = air_cir_node(a, id);
    if (n->idx != id) {
      free(defined);
      return cir_fail(err, id, n->block, "node idx mismatch");
    }
    if (n->order_pos != pos) {
      free(defined);
      return cir_fail(err, id, n->block, "node order_pos mismatch");
    }
    if (n->op == AIR_CIR_OP_NOP || n->op >= AIR_CIR_OP_COUNT) {
      free(defined);
      return cir_fail(err, id, n->block, "invalid or tombstoned opcode in live order");
    }
    if (n->block > a->nblocks) {
      free(defined);
      return cir_fail(err, id, n->block, "node block ID out of bounds");
    }
    if (n->block != prev_block) {
      prev_block = n->block;
      block_terminated = false;
    } else if (block_terminated && n->block != 0) {
      free(defined);
      return cir_fail(err, id, n->block, "instruction after block terminator");
    }
    if (n->home_id > a->nhomes) {
      free(defined);
      return cir_fail(err, id, n->block, "node home_id out of bounds");
    }
    if (n->op == AIR_CIR_OP_SWITCH && n->aux_index > a->nswitches) {
      free(defined);
      return cir_fail(err, id, n->block, "switch node references missing switch table");
    }
    if (n->op == AIR_CIR_OP_CALL && n->aux_index > a->ncalls) {
      free(defined);
      return cir_fail(err, id, n->block, "call node references missing call table");
    }
    if (n->mem_order > AIR_CIR_ORD_SIGNAL_FENCE) {
      free(defined);
      return cir_fail(err, id, n->block, "invalid memory ordering");
    }
    if (n->a < 0 || n->a > a->n || n->b < 0 || n->b > a->n || n->c < 0 || n->c > a->n) {
      free(defined);
      return cir_fail(err, id, n->block, "operand node ID out of bounds");
    }
    if (n->op == AIR_CIR_OP_PREFETCH &&
        (n->value_type.kind != AIR_CIR_TY_VOID || n->storage_type.kind != AIR_CIR_TY_VOID ||
         !n->a || n->b || n->c || n->imm > 7 || n->imm_hi ||
         n->mem_order != AIR_CIR_ORD_NONE || n->home_id || n->aux_index ||
         n->node_flags || n->subop || n->sym ||
         air_cir_node(a, n->a)->value_type.kind != AIR_CIR_TY_PTR)) {
      free(defined);
      return cir_fail(err, id, n->block, "invalid prefetch operands or control");
    }
    /* Same-block operands must be defined before use in execution order. */
    const int32_t ops[3] = {n->a, n->b, n->c};
    for (int k = 0; k < 3; ++k) {
      if (ops[k] == 0)
        continue;
      const AirCirNode *def = air_cir_node(a, ops[k]);
      if (def->op == AIR_CIR_OP_NOP) {
        free(defined);
        return cir_fail(err, id, n->block, "operand references tombstoned node");
      }
      if (def->op == AIR_CIR_OP_PREFETCH) {
        free(defined);
        return cir_fail(err, id, n->block, "operand references result-less prefetch node");
      }
      if (def->block == n->block && !defined[ops[k]]) {
        free(defined);
        return cir_fail(err, id, n->block, "same-block operand used before definition");
      }
    }
    if (n->op == AIR_CIR_OP_LOAD || n->op == AIR_CIR_OP_STORE) {
      const AirCirType st = n->storage_type;
      const AirCirStorageHome *h = cir_node_home(a, n);
      if (h && h->kind == AIR_CIR_HOME_BLOCK_VALUE &&
          (!h->is_private || !n->block ||
           h->storage_type.kind != st.kind || h->storage_type.bits != st.bits ||
           h->storage_type.size != st.size || h->storage_type.flags != st.flags ||
           (n->op == AIR_CIR_OP_LOAD && n->c <= 0))) {
        free(defined);
        return cir_fail(err, id, n->block, "invalid private block-value home or reaching definition");
      }
      if ((st.flags & AIR_CIR_TF_SEG_MASK) == AIR_CIR_TF_SEG_MASK) {
        free(defined);
        return cir_fail(err, id, n->block, "conflicting FS and GS segment flags");
      }
      if (st.size == 0) {
        free(defined);
        return cir_fail(err, id, n->block, "zero-sized memory operation");
      }
    }
    defined[id] = 1;
    if (air_cir_op_is_terminator(n->op))
      block_terminated = true;
  }

  for (uint32_t sw = 0; sw < a->nswitches; ++sw) {
    const AirCirSwitchDesc *d = &a->switches[sw];
    if (d->fallback_block > a->nblocks) {
      free(defined);
      return cir_fail(err, 0, d->fallback_block, "switch fallback block out of bounds");
    }
    if (d->case_start > a->nswitch_cases ||
        d->count > a->nswitch_cases - d->case_start) {
      free(defined);
      return cir_fail(err, 0, d->fallback_block, "switch case range out of bounds");
    }
    for (uint32_t k = 0; k < d->count; ++k) {
      uint32_t target = a->switch_cases[d->case_start + k].target_block;
      if (target == 0 || target > a->nblocks) {
        free(defined);
        return cir_fail(err, 0, target, "switch case target block out of bounds");
      }
    }
  }

  free(defined);
  return true;
}

void air_cir_dump(FILE *out, const AirCirArena *a) {
  if (!out || !a)
    return;
  fprintf(out, "AirCirArena dialect=%u nodes=%d live=%d blocks=%u homes=%u hazards=%u\n",
          (unsigned)a->dialect, a->n, a->n_order > 0 ? a->n_order - 1 : 0,
          a->nblocks, a->nhomes, a->nhazards);
  for (uint32_t h = 0; h < a->nhomes; ++h) {
    const AirCirStorageHome *hm = &a->homes[h];
    fprintf(out, "  home#%u kind=%u priv=%u vol=%u atom=%u size=%u align=%u off=%" PRId64 " %s\n",
            hm->id, (unsigned)hm->kind, (unsigned)hm->is_private,
            (unsigned)hm->is_volatile, (unsigned)hm->is_atomic,
            hm->storage_type.size, hm->storage_type.align, hm->frame_offset,
            hm->name ? hm->name : "");
  }
  for (int32_t pos = 1; pos < a->n_order; ++pos) {
    const AirCirNode *n = air_cir_node(a, a->order[pos]);
    const char *nm = air_cir_op_name(n->op);
    fprintf(out, "  [%d] v%d b%u %s a=v%d b=v%d c=v%d ty=(k%u,b%u,s%u,f0x%x) st=(k%u,b%u,s%u,f0x%x) home=%u mem=0x%x ord=%u ctrl=0x%x haz=0x%x\n",
            pos, n->idx, n->block, nm ? nm : "?", n->a, n->b, n->c,
            (unsigned)n->value_type.kind, n->value_type.bits, n->value_type.size,
            (unsigned)n->value_type.flags, (unsigned)n->storage_type.kind,
            n->storage_type.bits, n->storage_type.size, (unsigned)n->storage_type.flags,
            n->home_id, (unsigned)n->mem_effect, (unsigned)n->mem_order,
            (unsigned)n->ctrl_effect, (unsigned)n->hazard_flags);
  }
  for (uint32_t e = 0; e < a->nhazards; ++e) {
    const AirCirHazardEdge *h = &a->hazards[e];
    fprintf(out, "  hazard v%u -> v%u kinds=0x%x ord=%u alias=%u\n",
            h->from, h->to, (unsigned)h->kinds, (unsigned)h->min_order, (unsigned)h->alias_kind);
  }
}

static inline bool cir_is_native_i32(const AirCirLowerPolicy *policy, AirCirType t) {
  return policy->native_i32 && t.kind == AIR_CIR_TY_INT &&
         !(t.flags & AIR_CIR_TF_BOOL) && t.bits == 32u && t.size == 4u;
}

static inline AirType cir_word_type(const AirCirLowerPolicy *policy, AirCirType t) {
  if (cir_is_native_i32(policy, t))
    return air_cir_type_is_unsigned(t) ? AIR_U32 : AIR_I32;
  return air_cir_type_to_air_word(t, policy->default_int_carrier);
}

/* ---- Shared typed CIR -> AIR lowering consumer ---- */
static unsigned cir_normalize_value(void *ctx, AirScalarEmit emit,
                                    const AirCirLowerPolicy *policy,
                                    unsigned val, AirCirType t) {
  if (!policy->normalize_narrow)
    return val;
  if (t.kind == AIR_CIR_TY_BOOL || (t.flags & AIR_CIR_TF_BOOL))
    return air_lower_scalar_truth(ctx, emit, AIR_U64, AIR_U64, val);
  if (t.kind != AIR_CIR_TY_INT || t.bits >= 64u)
    return val;
  if (cir_is_native_i32(policy, t))
    return val;
  AirType at = air_cir_type_to_air_word(t, policy->default_int_carrier);
  if (t.bits == 8u || t.bits == 16u || t.bits == 32u) {
    AirValue ext = air_integer_extend_bytes(val, t.bits / 8u,
                                            !air_cir_type_is_unsigned(t), at);
    return emit(ctx, ext);
  }
  if (air_cir_type_is_unsigned(t)) {
    unsigned mask = emit(ctx, (AirValue){
        .op = AIR_IMM, .type = AIR_U64, .imm = (UINT64_C(1) << t.bits) - 1u});
    return emit(ctx, (AirValue){.op = AIR_AND, .type = AIR_U64, .a = val, .b = mask});
  }
  unsigned shift = emit(ctx, (AirValue){
      .op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)(64u - t.bits)});
  unsigned left = emit(ctx, (AirValue){
      .op = AIR_SHL, .type = AIR_I64, .a = val, .b = shift});
  return emit(ctx, (AirValue){.op = AIR_SAR, .type = AIR_I64, .a = left, .b = shift});
}

static bool cir_valid_scalar_mem_width(uint32_t bytes) {
  return bytes == 1u || bytes == 2u || bytes == 4u || bytes == 8u;
}

static bool cir_valid_atomic_scalar(AirCirType t) {
  bool floating = t.kind == AIR_CIR_TY_FLOAT && (t.bits == 32u || t.bits == 64u);
  if (!cir_valid_scalar_mem_width(t.size) || t.align < t.size)
    return false;
  if (t.kind != AIR_CIR_TY_INT && t.kind != AIR_CIR_TY_PTR && !floating)
    return false;
  if (t.kind == AIR_CIR_TY_INT && !(t.flags & AIR_CIR_TF_BOOL) && t.bits != t.size * 8u)
    return false;
  return true;
}

static unsigned cir_scalar_mem_aux(AirCirType t, bool is_load) {
  AirIntegerStorage storage;
  if (t.kind == AIR_CIR_TY_INT && !(t.flags & ~AIR_CIR_TF_UNSIGNED) &&
      air_query_integer_storage((t.flags & AIR_CIR_TF_UNSIGNED)
                                    ? AIR_STORAGE_UNSIGNED_INTEGER
                                    : AIR_STORAGE_SIGNED_INTEGER,
                                t.bits, t.size, t.align, &storage)) {
    return is_load ? air_integer_storage_load_aux(storage)
                   : air_integer_storage_store_aux(storage);
  }
  bool is_fp = air_cir_type_is_fp(t);
  bool is_uns = air_cir_type_is_unsigned(t);
  return t.size | (is_fp ? 32u : (is_load && !is_uns ? 16u : 0u));
}

bool air_cir_lower_node(void *ctx, AirScalarEmit emit,
                        const AirCirLowerPolicy *policy,
                        const AirCirNode *n, AirCirType lhs_type,
                        unsigned a, unsigned b, unsigned c,
                        unsigned *result_out) {
  (void)c;
  if (!emit || !policy || !n || !result_out)
    return false;

  const AirCirType vt = n->value_type;
  const AirCirType st = n->storage_type.kind != AIR_CIR_TY_VOID ? n->storage_type : vt;

  switch ((AirCirOp)n->op) {
  case AIR_CIR_OP_LOAD: {
    if (!cir_valid_scalar_mem_width(st.size))
      return false;
    if (st.kind != AIR_CIR_TY_INT && st.kind != AIR_CIR_TY_PTR &&
        st.kind != AIR_CIR_TY_BOOL &&
        !(st.kind == AIR_CIR_TY_FLOAT && (st.bits == 32u || st.bits == 64u)))
      return false;
    if (air_cir_type_is_int(st) && st.bits > 64u)
      return false;
    AirType at = cir_word_type(policy, vt);
    bool is_fp = air_cir_type_is_fp(st);
    bool is_uns = air_cir_type_is_unsigned(st);
    if (st.flags & AIR_CIR_TF_SEG_MASK) {
      if (!policy->use_x64_seg_ops ||
          (st.flags & AIR_CIR_TF_SEG_MASK) == AIR_CIR_TF_SEG_MASK)
        return false;
      unsigned bits = emit(ctx, (AirValue){
          .op = AIR_X64_SEG_LOAD,
          .type = AIR_U64,
          .a = a,
          .aux = (int)(st.size | (!is_fp && !is_uns ? 16u : 0u)),
          .imm = (st.flags & AIR_CIR_TF_SEG_GS) != 0 ? 1u : 0u,
      });
      *result_out = is_fp
          ? emit(ctx, (AirValue){.op = AIR_BITCAST_I2F, .type = at, .a = bits})
          : cir_is_native_i32(policy, vt)
          ? emit(ctx, (AirValue){.op = AIR_COPY, .type = at, .a = bits})
          : cir_normalize_value(ctx, emit, policy, bits, vt);
      return true;
    }
    if ((st.flags & AIR_CIR_TF_ATOMIC) || air_cir_mem_order_is_atomic(n->mem_order)) {
      if (!policy->use_x64_atomic_ops || !cir_valid_atomic_scalar(st))
        return false;
      unsigned old = emit(ctx, (AirValue){
          .op = AIR_X64_ATOMIC_LOAD, .type = AIR_U64, .a = a, .aux = (int)st.size});
      *result_out = is_fp
          ? emit(ctx, (AirValue){.op = AIR_BITCAST_I2F, .type = at, .a = old})
          : cir_is_native_i32(policy, vt)
          ? emit(ctx, (AirValue){.op = AIR_COPY, .type = at, .a = old})
          : cir_normalize_value(ctx, emit, policy, old, vt);
      return true;
    }
    unsigned mode = cir_scalar_mem_aux(st, true);
    if ((st.flags & AIR_CIR_TF_VOLATILE) || n->mem_order == AIR_CIR_ORD_VOLATILE)
      mode |= AIR_MEM_VOLATILE;
    unsigned loaded = emit(ctx, (AirValue){
        .op = AIR_LOAD, .type = at, .a = a, .aux = (int)mode});
    *result_out = cir_normalize_value(ctx, emit, policy, loaded, vt);
    return true;
  }

  case AIR_CIR_OP_STORE: {
    if (!cir_valid_scalar_mem_width(st.size))
      return false;
    if (st.kind != AIR_CIR_TY_INT && st.kind != AIR_CIR_TY_PTR &&
        st.kind != AIR_CIR_TY_BOOL &&
        !(st.kind == AIR_CIR_TY_FLOAT && (st.bits == 32u || st.bits == 64u)))
      return false;
    if (air_cir_type_is_int(st) && st.bits > 64u)
      return false;
    bool is_fp = air_cir_type_is_fp(st);
    if (st.flags & AIR_CIR_TF_SEG_MASK) {
      if (!policy->use_x64_seg_ops ||
          (st.flags & AIR_CIR_TF_SEG_MASK) == AIR_CIR_TF_SEG_MASK)
        return false;
      unsigned val = is_fp
          ? emit(ctx, (AirValue){.op = AIR_BITCAST_F2I, .type = AIR_U64, .a = b})
          : cir_is_native_i32(policy, st)
          ? emit(ctx, (AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = b, .aux = 4})
          : b;
      emit(ctx, (AirValue){
          .op = AIR_X64_SEG_STORE,
          .type = AIR_U64,
          .a = a,
          .b = val,
          .aux = (int)st.size,
          .imm = (st.flags & AIR_CIR_TF_SEG_GS) != 0 ? 1u : 0u,
      });
      *result_out = 0;
      return true;
    }
    if ((st.flags & AIR_CIR_TF_ATOMIC) || air_cir_mem_order_is_atomic(n->mem_order)) {
      if (!policy->use_x64_atomic_ops || !cir_valid_atomic_scalar(st))
        return false;
      AirType at = cir_word_type(policy, st);
      unsigned val = is_fp
          ? emit(ctx, (AirValue){.op = AIR_BITCAST_F2I, .type = AIR_U64, .a = b})
          : cir_is_native_i32(policy, st)
          ? emit(ctx, (AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = b, .aux = 4})
          : b;
      unsigned old = emit(ctx, (AirValue){
          .op = AIR_X64_ATOMIC_EXCHANGE, .type = AIR_U64, .a = a, .b = val, .aux = (int)st.size});
      if (is_fp)
        (void)emit(ctx, (AirValue){.op = AIR_BITCAST_I2F, .type = at, .a = old});
      else if (!cir_is_native_i32(policy, st))
        (void)cir_normalize_value(ctx, emit, policy, old, st);
      *result_out = 0;
      return true;
    }
    unsigned mode = cir_scalar_mem_aux(st, false);
    if ((st.flags & AIR_CIR_TF_VOLATILE) || n->mem_order == AIR_CIR_ORD_VOLATILE)
      mode |= AIR_MEM_VOLATILE;
    emit(ctx, (AirValue){
        .op = AIR_STORE, .type = AIR_U64, .a = a, .b = b, .aux = (int)mode});
    *result_out = 0;
    return true;
  }

  case AIR_CIR_OP_SHL:
  case AIR_CIR_OP_SHR: {
    if (!air_cir_type_is_scalar_int_or_ptr(vt))
      return false;
    bool is_signed = !air_cir_type_is_unsigned(vt);
    AirType at = cir_word_type(policy, vt);
    AirShiftRotateDesc desc = {
      .op = n->op == AIR_CIR_OP_SHL ? AIR_SHIFT_SHL
            : is_signed ? AIR_SHIFT_SAR : AIR_SHIFT_SHR,
      .bits = vt.bits,
      .is_signed = is_signed,
      .carrier = at,
      .mask_mode = AIR_SHIFT_MASK_NONE,
      .normalize_result = policy->normalize_narrow != 0 && !cir_is_native_i32(policy, vt),
    };
    return air_lower_shift_rotate(ctx, emit, desc, a, b, result_out);
  }

  case AIR_CIR_OP_ADD:
  case AIR_CIR_OP_PTRADD:
  case AIR_CIR_OP_SUB:
  case AIR_CIR_OP_MUL:
  case AIR_CIR_OP_DIV:
  case AIR_CIR_OP_MOD:
  case AIR_CIR_OP_AND:
  case AIR_CIR_OP_OR:
  case AIR_CIR_OP_XOR:
  case AIR_CIR_OP_NEG:
  case AIR_CIR_OP_BNOT: {
    /* Floating-point binary/unary arithmetic: only the exact F32/F64 forms
     * (x87 80-bit, complex and vector values stay on the legacy path). */
    if (air_cir_type_is_fp(vt)) {
      if (vt.bits != 32u && vt.bits != 64u)
        return false;
      AirOp fop;
      switch ((AirCirOp)n->op) {
      case AIR_CIR_OP_ADD: fop = AIR_FADD; break;
      case AIR_CIR_OP_SUB: fop = AIR_FSUB; break;
      case AIR_CIR_OP_MUL: fop = AIR_FMUL; break;
      case AIR_CIR_OP_DIV: fop = AIR_FDIV; break;
      case AIR_CIR_OP_NEG: fop = AIR_FNEG; break;
      default: return false;
      }
      *result_out = emit(ctx, (AirValue){
          .op = fop, .type = air_cir_type_to_air_word(vt, policy->default_int_carrier),
          .a = a, .b = n->op == AIR_CIR_OP_NEG ? 0u : b});
      return true;
    }
    if (!air_cir_type_is_scalar_int_or_ptr(vt))
      return false;
    AirType at = cir_word_type(policy, vt);
    bool is_uns = air_cir_type_is_unsigned(vt);
    bool unary = (n->op == AIR_CIR_OP_NEG || n->op == AIR_CIR_OP_BNOT);
    AirOp aop;
    switch ((AirCirOp)n->op) {
    case AIR_CIR_OP_ADD:
    case AIR_CIR_OP_PTRADD: aop = AIR_ADD; break;
    case AIR_CIR_OP_SUB:    aop = AIR_SUB; break;
    case AIR_CIR_OP_MUL:    aop = AIR_MUL; break;
    case AIR_CIR_OP_DIV:    aop = is_uns ? AIR_UDIV : AIR_SDIV; break;
    case AIR_CIR_OP_MOD:    aop = is_uns ? AIR_UMOD : AIR_SMOD; break;
    case AIR_CIR_OP_AND:    aop = AIR_AND; break;
    case AIR_CIR_OP_OR:     aop = AIR_OR; break;
    case AIR_CIR_OP_XOR:    aop = AIR_XOR; break;
    case AIR_CIR_OP_NEG:    aop = AIR_NEG; break;
    case AIR_CIR_OP_BNOT:   aop = AIR_BNOT; break;
    default: return false;
    }
    uint8_t vflags = 0;
    if (policy->signed_nsw && (AirCirOp)n->op != AIR_CIR_OP_PTRADD &&
        vt.kind == AIR_CIR_TY_INT && !is_uns && !(vt.flags & AIR_CIR_TF_BOOL) &&
        air_op_allows_wrap_flags(aop)) {
      if (vt.bits == 32u) vflags = (uint8_t)(AIR_FLAG_NSW | AIR_FLAG_NSW32);
      else if (vt.bits == 64u) vflags = AIR_FLAG_NSW;
    }
    if (n->op == AIR_CIR_OP_ADD && n->node_flags == AIR_CIR_ARITH_NUW &&
        vt.kind == AIR_CIR_TY_INT && vt.bits == 32u &&
        vt.flags == AIR_CIR_TF_UNSIGNED && at == AIR_U32)
      vflags |= AIR_FLAG_NUW;
    unsigned raw = emit(ctx, (AirValue){
        .op = aop, .type = at, .a = a, .b = unary ? 0u : b, .flags = vflags});
    *result_out = cir_normalize_value(ctx, emit, policy, raw, vt);
    return true;
  }

  case AIR_CIR_OP_EQ:
  case AIR_CIR_OP_NE:
  case AIR_CIR_OP_LT:
  case AIR_CIR_OP_LE:
  case AIR_CIR_OP_GT:
  case AIR_CIR_OP_GE: {
    bool fp_lhs = air_cir_type_is_fp(lhs_type);
    if (fp_lhs) {
      if (lhs_type.bits != 32u && lhs_type.bits != 64u)
        return false;
    } else if (!air_cir_type_is_scalar_int_or_ptr(lhs_type)) {
      return false;
    }
    bool is_uns = !fp_lhs && air_cir_type_is_unsigned(lhs_type);
    int cc;
    switch ((AirCirOp)n->op) {
    case AIR_CIR_OP_EQ: cc = AIR_CC_EQ; break;
    case AIR_CIR_OP_NE: cc = AIR_CC_NE; break;
    case AIR_CIR_OP_LT: cc = is_uns ? AIR_CC_ULT : AIR_CC_SLT; break;
    case AIR_CIR_OP_LE: cc = is_uns ? AIR_CC_ULE : AIR_CC_SLE; break;
    case AIR_CIR_OP_GT: cc = is_uns ? AIR_CC_UGT : AIR_CC_SGT; break;
    case AIR_CIR_OP_GE: cc = is_uns ? AIR_CC_UGE : AIR_CC_SGE; break;
    default: return false;
    }
    *result_out = emit(ctx, (AirValue){
        .op = fp_lhs ? AIR_FCMP : AIR_ICMP,
        .type = policy->cmp_result_type, .a = a, .b = b, .aux = cc});
    return true;
  }

  case AIR_CIR_OP_COPY: {
    /* Aggregate byte copy of 1..128 bytes; wider copies stay on the legacy
     * memmove path. Matches copy_object()'s AIR_MEMORY copy mode (dst, src, size). */
    if (st.size == 0u || st.size > 128u)
      return false;
    emit(ctx, (AirValue){
        .op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0), .type = AIR_U64, .a = a, .b = b, .imm = st.size});
    *result_out = a;
    return true;
  }

  case AIR_CIR_OP_CAST: {
    /* Scalar casts mirror the C23 cast() helper: bool truth, F32<->F64
     * FCONVERT, int->float I2F/U2F, float->int F2U/F2I + narrow normalize,
     * and integer normalization. x87 80-bit stays on the legacy path. */
    const AirCirType from = lhs_type, to = vt;
    if (to.flags & AIR_CIR_TF_BOOL) {
      bool from_scalar = air_cir_type_is_scalar_int_or_ptr(from);
      bool from_fp = air_cir_type_is_fp(from) && (from.bits == 32u || from.bits == 64u);
      if (!from_scalar && !from_fp)
        return false;
      AirType zt = cir_word_type(policy, from);
      *result_out = air_lower_scalar_truth(ctx, emit, zt, AIR_U64, a);
      return true;
    }
    bool to_fp = air_cir_type_is_fp(to), from_fp = air_cir_type_is_fp(from);
    AirType at = cir_word_type(policy, to);
    if (to_fp && from_fp) {
      if ((to.bits != 32u && to.bits != 64u) || (from.bits != 32u && from.bits != 64u))
        return false;
      *result_out = to.bits == from.bits
          ? a : emit(ctx, (AirValue){.op = AIR_FCONVERT, .type = at, .a = a});
      return true;
    }
    if (to_fp) {
      if ((to.bits != 32u && to.bits != 64u) || !air_cir_type_is_scalar_int_or_ptr(from))
        return false;
      *result_out = emit(ctx, (AirValue){
          .op = air_cir_type_is_unsigned(from) ? AIR_U2F : AIR_I2F, .type = at, .a = a});
      return true;
    }
    if (from_fp) {
      if ((from.bits != 32u && from.bits != 64u) ||
          !air_cir_type_is_scalar_int_or_ptr(to))
        return false;
      a = emit(ctx, (AirValue){
          .op = air_cir_type_is_unsigned(to) ? AIR_F2U : AIR_F2I, .type = at, .a = a});
    } else if (!air_cir_type_is_scalar_int_or_ptr(from) ||
               !air_cir_type_is_scalar_int_or_ptr(to)) {
      return false;
    } else if (cir_is_native_i32(policy, from) && !cir_is_native_i32(policy, to)) {
      if (to.kind == AIR_CIR_TY_PTR || to.bits >= 64u) {
        *result_out = emit(ctx, (AirValue){
            .op = air_cir_type_is_unsigned(from) ? AIR_ZEXT : AIR_SEXT,
            .type = at, .a = a, .aux = 4});
        return true;
      }
      if (to.bits > 32u) {
        a = emit(ctx, (AirValue){
            .op = air_cir_type_is_unsigned(from) ? AIR_ZEXT : AIR_SEXT,
            .type = air_cir_type_is_unsigned(from) ? AIR_U64 : AIR_I64,
            .a = a, .aux = 4});
      }
    } else if (cir_is_native_i32(policy, to)) {
      AirType ft = cir_word_type(policy, from);
      *result_out = (ft == at)
          ? a : emit(ctx, (AirValue){.op = AIR_COPY, .type = at, .a = a});
      return true;
    }
    *result_out = cir_normalize_value(ctx, emit, policy, a, to);
    return true;
  }

  default:
    return false;
  }
}

bool air_cir_lower_terminator(const AirCirArena *a, void *ctx,
                              const AirCirLowerPolicy *policy,
                              const AirCirNode *n, unsigned value) {
  if (!a || !policy || !n)
    return false;
  switch ((AirCirOp)n->op) {
  case AIR_CIR_OP_SWITCH: {
    if (!policy->emit_switch || n->aux_index == 0 || n->aux_index > a->nswitches)
      return false;
    const AirCirSwitchDesc *desc = &a->switches[n->aux_index - 1u];
    if (desc->case_start > a->nswitch_cases ||
        desc->count > a->nswitch_cases - desc->case_start)
      return false;
    const AirCirSwitchCase *cases =
        desc->count ? a->switch_cases + desc->case_start : NULL;
    return policy->emit_switch(ctx, value, desc, cases);
  }
  default:
    return false;
  }
}

bool air_cir_lower_call(const AirCirArena *a, void *ctx,
                        const AirCirLowerPolicy *policy,
                        const AirCirNode *n, unsigned callee,
                        const unsigned *arg_values, unsigned *result_out) {
  if (!a || !policy || !policy->emit_call || !n || !result_out)
    return false;
  if (n->op != AIR_CIR_OP_CALL || n->aux_index == 0 || n->aux_index > a->ncalls)
    return false;
  const AirCirCallDesc *desc = &a->calls[n->aux_index - 1u];
  if (desc->arg_start > a->ncall_args ||
      desc->nargs > a->ncall_args - desc->arg_start)
    return false;
  if (desc->nargs && !arg_values)
    return false;
  const AirCirType *arg_types =
      desc->nargs ? a->call_arg_types + desc->arg_start : NULL;
  const uint8_t *arg_abi =
      desc->nargs && a->call_arg_abi ? a->call_arg_abi + desc->arg_start : NULL;
  return policy->emit_call(ctx, desc, arg_values, arg_abi, arg_types,
                           n->value_type, callee, result_out);
}
