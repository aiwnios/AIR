#include "scalar_profile.h"
#include "air/bytecode.h"
#include "air/block_ir.h"
#include "air/tier.h"
#include "air/ssa_lower_ops.h"
#include "interpret_private.h"
#include <stdlib.h>

static int word_type(AirType t) { return t == AIR_I64 || t == AIR_U64; }
static int scalar_type(AirType t) { return word_type(t) || t == AIR_BOOL; }

/* These subset checks run before air_valid, so unreachable or target-specific
 * instructions cannot cause it to follow any of the unadmitted side tables. */
static int scalar_op(const AirValue *v) {
  if(v->op==AIR_WORD_BUILTIN)return air_word_builtin_is(v,AIR_WORD_OP_POPCNT);
  switch (v->op) {
  case AIR_NOP: case AIR_ARG: case AIR_IMM: case AIR_COPY:
  case AIR_VGET: case AIR_VSET: case AIR_ZERO: case AIR_NEG: case AIR_BNOT:
  case AIR_MEMCHR:
  case AIR_STRLEN:
  case AIR_GF2P8AFFINE:
  case AIR_CLMUL:
  case AIR_BYTE_XLAT:
  case AIR_BYTE_SCAN_LUT:
  case AIR_CUSE:
  case AIR_STRCPY:
  case AIR_BLIT_KEY8:
  case AIR_SEXT: case AIR_ZEXT:
  case AIR_ADD: case AIR_SUB: case AIR_MUL:
  case AIR_SDIV: case AIR_SMOD: case AIR_UDIV: case AIR_UMOD:
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR:
  case AIR_SAR: case AIR_ICMP: case AIR_SELECT:
    return 1;
  default:
    return 0;
  }
}

static int scalar_exit(AirExit exit) {
  return exit == AIR_NEXT || exit == AIR_RET || exit == AIR_JMP ||
         exit == AIR_JNZ || exit == AIR_TRAP;
}

static int has_result(const AirValue *v) {
  return v->op != AIR_NOP && v->op != AIR_VSET && v->op != AIR_STORE;
}

static int scalar_operands(const AirFunction *f, const AirValue *v) {
  int n = air_mode_arity(v->op, v->aux);
  const AirValue *a = n > 0 ? &f->v[v->a] : NULL;
  const AirValue *b = n > 1 ? &f->v[v->b] : NULL;
  const AirValue *c = n > 2 ? &f->v[v->c] : NULL;
  if ((a && !has_result(a)) || (b && !has_result(b)) || (c && !has_result(c)))
    return 0;
  switch (v->op) {
  case AIR_LOAD: case AIR_STORE:
    return v->type == AIR_U64 && word_type(a->type) && (!b || word_type(b->type)) &&
           (v->aux == 1 || v->aux == 2 || v->aux == 4 || v->aux == 8);
  case AIR_MEMCHR:
    return v->type == AIR_U64 && word_type(a->type) && word_type(b->type) &&
           word_type(c->type);
  case AIR_STRLEN:
    return v->type == AIR_U64 && word_type(a->type);
  case AIR_WORD_BUILTIN:
    return air_word_builtin_is(v,AIR_WORD_OP_POPCNT)&&word_type(v->type)&&word_type(a->type);
  case AIR_GF2P8AFFINE:
    return word_type(v->type) && word_type(a->type) && word_type(b->type) && v->imm <= 255u;
  case AIR_CLMUL:
    return word_type(v->type) && word_type(a->type) && word_type(b->type) && (v->aux == 0 || v->aux == 1);
  case AIR_CUSE:
    return word_type(v->type) && word_type(a->type) && word_type(b->type) && word_type(c->type) && v->imm >= 1u && v->imm <= 255u;
  case AIR_STRCPY:
    return word_type(v->type) && word_type(a->type) && word_type(b->type);
  case AIR_BLIT_KEY8:
    return word_type(v->type) && word_type(a->type) && word_type(b->type) && word_type(c->type) && v->imm <= 255u;
  case AIR_BYTE_XLAT:
    return word_type(v->type) && word_type(a->type) && word_type(b->type) && word_type(c->type);
  case AIR_BYTE_SCAN_LUT:
    return word_type(v->type) && word_type(a->type) && word_type(b->type);
  case AIR_ARG: return word_type(v->type);
  case AIR_IMM: return v->type != AIR_BOOL || v->imm <= 1;
  case AIR_NOP: return 1;
  case AIR_COPY: return v->type == a->type || (word_type(v->type) && word_type(a->type));
  case AIR_VGET: return v->type == f->vars[v->imm].type;
  case AIR_VSET: return v->type == f->vars[v->imm].type && v->type == a->type;
  case AIR_ZERO: return 1;
  case AIR_ICMP:
    return (word_type(a->type) && word_type(b->type)) ||
           (a->type == AIR_BOOL && b->type == AIR_BOOL &&
            (v->aux == AIR_CC_EQ || v->aux == AIR_CC_NE));
  case AIR_AND: case AIR_OR: case AIR_XOR:
    return v->type == AIR_BOOL ? a->type == AIR_BOOL && b->type == AIR_BOOL
                               : word_type(a->type) && word_type(b->type);
  case AIR_SELECT:
    return v->type == AIR_BOOL ? b->type == AIR_BOOL && c->type == AIR_BOOL
                               : word_type(b->type) && word_type(c->type);
  case AIR_SEXT: case AIR_ZEXT:
    return word_type(v->type) && word_type(a->type) &&
           (v->aux == 1 || v->aux == 2 || v->aux == 4);
  default:
    return word_type(v->type) && word_type(a->type) && (!b || word_type(b->type));
  }
}

AirInterpretStatus air_scalar_validate_memory(const AirFunction *f, size_t guest_bytes) {
  if (guest_bytes > AIR_BYTECODE_MAX_GUEST_BYTES) return AIR_INTERPRET_INVALID;
  if (!f || !f->nb || f->nb > AIR_MAX_BLOCKS || f->nv > AIR_MAX_VALUES ||
      f->nvars > AIR_MAX_VALUES || f->argc > AIR_MAX_VALUES ||
      !f->block || (f->nv && !f->v) || (f->nvars && !f->vars))
    return AIR_INTERPRET_INVALID;

  if (f->ret_f64 || f->sysv_ret_abi || f->is_vararg || f->param_stack ||
      f->ncalls || f->ncall_args || f->nasms || f->npins || f->nswitches ||
      f->nswitch_cases || f->frame_size || f->neg_span || f->extra_frame ||
      f->has_setjmp || f->x64_gnu_setjmp)
    return AIR_INTERPRET_UNSUPPORTED;

  if (f->param_f64)
    for (unsigned i = 0; i < f->argc; ++i)
      if (f->param_f64[i]) return AIR_INTERPRET_UNSUPPORTED;

  for (unsigned i = 0; i < f->nvars; ++i) {
    if ((unsigned)f->vars[i].type >= AIR_TYPE_COUNT) return AIR_INTERPRET_INVALID;
    if (!scalar_type(f->vars[i].type)) return AIR_INTERPRET_UNSUPPORTED;
  }

  for (unsigned i = 0; i < f->nv; ++i) {
    const AirValue *v = &f->v[i];
    if ((unsigned)v->op >= AIR_OP_COUNT || (unsigned)v->type >= AIR_TYPE_COUNT)
      return AIR_INTERPRET_INVALID;
    if (air_mem_is_volatile(v)) return AIR_INTERPRET_UNSUPPORTED;
    if (!scalar_type(v->type) || (!scalar_op(v) &&
        !(guest_bytes && (v->op == AIR_LOAD || v->op == AIR_STORE ||
                          v->op == AIR_MEMCHR || v->op == AIR_STRLEN ||
                          v->op == AIR_BYTE_XLAT || v->op == AIR_BYTE_SCAN_LUT || v->op == AIR_CUSE || v->op == AIR_STRCPY || v->op == AIR_BLIT_KEY8))))
      return AIR_INTERPRET_UNSUPPORTED;
  }

  for (unsigned k = 0; k < f->nb; ++k) {
    if ((unsigned)f->block[k].exit >= AIR_EXIT_COUNT) return AIR_INTERPRET_INVALID;
    if (!scalar_exit(f->block[k].exit)) return AIR_INTERPRET_UNSUPPORTED;
  }

  if (!air_valid(f)) return AIR_INTERPRET_INVALID;
  for (unsigned i = 0; i < f->nv; ++i)
    if (!scalar_operands(f, &f->v[i])) return AIR_INTERPRET_INVALID;
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    if (air_exit_has_value(b->exit) && !has_result(&f->v[b->result]))
      return AIR_INTERPRET_INVALID;
  }
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_scalar_validate(const AirFunction *f) {
  return air_scalar_validate_memory(f, 0);
}

typedef struct {
  uint64_t word;
  unsigned initialized:1;
} InterpretSlot;

/* Shared engine for the validating public entry and the prevalidated
 * internal one. `validate` is the only behavioural difference. */
static AirInterpretStatus air_interpret_memory_impl(const AirFunction *f,
                                                    const uint64_t *args, size_t argc,
                                                    uint64_t fuel, size_t guest_bytes,
                                                    uint64_t *result, int validate) {
  if (!result || !f || argc != f->argc || (argc && !args))
    return AIR_INTERPRET_INVALID;
  if (f->ssa_mode) {
    AirFunction tmp;
    if (!air_function_clone(f, &tmp)) return AIR_INTERPRET_NO_MEMORY;
    if (!air_ssa_fn_verify(&tmp) || !air_ssa_lower_cisc_ops(AIR_TARGET_X64_SYSV, &tmp) ||
        !air_ssa_expand_edges(&tmp)) {
      air_function_free(&tmp);
      return AIR_INTERPRET_INVALID;
    }
    AirInterpretStatus st = air_interpret_memory_impl(&tmp, args, argc, fuel, guest_bytes, result, 1);
    air_function_free(&tmp);
    return st;
  }
  AirInterpretStatus status = AIR_INTERPRET_OK;
  if (validate) {
    status = air_scalar_validate_memory(f, guest_bytes);
    if (status != AIR_INTERPRET_OK) return status;
  }
  if (!fuel) return AIR_INTERPRET_FUEL_EXHAUSTED;

  /* Only the current block's local SSA values can be referenced. A loop
   * overwrites its scratch before use; unlike virtual vars no clearing needed. */
  unsigned scratch_words = 0;
  for (unsigned k = 0; k < f->nb; ++k) {
    unsigned local = f->block[k].end - f->block[k].start;
    if (local > scratch_words) scratch_words = local;
  }
  uint64_t *scratch = scratch_words ? calloc(scratch_words, sizeof *scratch) : NULL;
  InterpretSlot *slots = f->nvars ? calloc(f->nvars, sizeof *slots) : NULL;
  uint8_t *guest = guest_bytes ? calloc(guest_bytes, 1) : NULL;
  if ((scratch_words && !scratch) || (f->nvars && !slots) || (guest_bytes && !guest)) {
    status = AIR_INTERPRET_NO_MEMORY;
    goto done;
  }

  for (unsigned k = 0;;) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; ++i) {
      if (!fuel) { status = AIR_INTERPRET_FUEL_EXHAUSTED; goto done; }
      --fuel;
      const AirValue *v = &f->v[i];
      int n = air_mode_arity(v->op, v->aux);
      uint64_t a = n > 0 ? scratch[v->a - b->start] : 0;
      uint64_t rhs = n > 1 ? scratch[v->b - b->start] : 0;
      uint64_t third = n > 2 ? scratch[v->c - b->start] : 0;
      uint64_t x = 0;
      switch (v->op) {
      case AIR_NOP: break;
      case AIR_FENCE: {
        unsigned ord = (unsigned)(v->mode & 0xfu);
        if (ord == AIR_ORD_SEQ_CST) __atomic_thread_fence(__ATOMIC_SEQ_CST);
        else if (ord == AIR_ORD_ACQ_REL) __atomic_thread_fence(__ATOMIC_ACQ_REL);
        else if (ord == AIR_ORD_ACQUIRE) __atomic_thread_fence(__ATOMIC_ACQUIRE);
        else if (ord == AIR_ORD_RELEASE) __atomic_thread_fence(__ATOMIC_RELEASE);
        break;
      }
      case AIR_ARG: x = args[v->imm]; break;
      case AIR_IMM: x = v->imm; break;
      case AIR_COPY: x = a; break;
      case AIR_VGET:
        if (!slots[v->imm].initialized) { status = AIR_INTERPRET_UNINITIALIZED; goto done; }
        x = slots[v->imm].word;
        break;
      case AIR_VSET:
        slots[v->imm].word = a;
        slots[v->imm].initialized = 1;
        break;
      case AIR_LOAD: case AIR_STORE: {
        size_t width = (unsigned)v->aux; /* verified 1, 2, 4 or 8 */
        if (width > guest_bytes || a > guest_bytes - width) {
          status = AIR_INTERPRET_MEMORY_BOUNDS;
          goto done;
        }
        uint8_t *at = guest + (size_t)a;
        for (size_t j = 0; j < width; ++j) {
          if (v->op == AIR_LOAD) x |= (uint64_t)at[j] << (8 * j);
          else at[j] = (uint8_t)(rhs >> (8 * j));
        }
        break;
      }
      case AIR_MEMCHR: {
        size_t len = (size_t)third;
        if (len && (len > guest_bytes || a > guest_bytes - len)) {
          status = AIR_INTERPRET_MEMORY_BOUNDS;
          goto done;
        }
        x = 0;
        if (len) {
          const uint8_t *hit = memchr(guest + (size_t)a, (int)(rhs & 0xffu), len);
          if (hit) x = (uint64_t)(hit - guest);
        }
        break;
      }
      case AIR_STRLEN: {
        size_t at = (size_t)a;
        x = 0;
        for (;;) {
          if (at >= guest_bytes) { status = AIR_INTERPRET_MEMORY_BOUNDS; goto done; }
          if (!guest[at]) break;
          at++; x++;
        }
        break;
      }
      case AIR_WORD_BUILTIN: {
        uint64_t t = a;
        x = 0;
        while (t) { t &= t - 1u; x++; }
        break;
      }
      case AIR_GF2P8AFFINE: {
        x = 0;
        for (unsigned k = 0; k < 8u; k++) {
          uint8_t xk = (uint8_t)(a >> (8u * k));
          uint8_t res = (uint8_t)(v->imm & 0xffu);
          for (unsigned j = 0; j < 8u; j++) {
            uint8_t row = (uint8_t)(rhs >> (8u * j));
            uint8_t p = (uint8_t)(xk & row);
            p ^= p >> 4; p ^= p >> 2; p ^= p >> 1;
            res ^= (uint8_t)((p & 1u) << (7u - j));
          }
          x |= (uint64_t)res << (8u * k);
        }
        break;
      }
      case AIR_BYTE_XLAT: {
        size_t dp = (size_t)a, len = (size_t)rhs, lp = (size_t)scratch[v->c - b->start];
        if (lp > guest_bytes || guest_bytes - lp < 256u ||
            dp > guest_bytes || guest_bytes - dp < len) {
          status = AIR_INTERPRET_MEMORY_BOUNDS; goto done;
        }
        for (size_t k = 0; k < len; k++)
          guest[dp + k] = guest[lp + guest[dp + k]];
        x = a;
        break;
      }
      case AIR_CLMUL: {
        uint64_t lo = 0, hi = 0;
        for (unsigned bi = 0; bi < 64u; bi++) {
          if ((rhs >> bi) & 1u) {
            lo ^= (a << bi);
            if (bi) hi ^= (a >> (64u - bi));
          }
        }
        x = v->aux ? hi : lo;
        break;
      }
      case AIR_CUSE: {
        size_t p1 = (size_t)a, p2 = (size_t)rhs, len = (size_t)scratch[v->c - b->start];
        if (p1 > guest_bytes || guest_bytes - p1 < len ||
            p2 > guest_bytes || guest_bytes - p2 < len) {
          status = AIR_INTERPRET_MEMORY_BOUNDS; goto done;
        }
        uint64_t need = v->imm, run = 0, res = len;
        for (size_t idx = 0; idx < len; idx++) {
          if (guest[p1 + idx] == guest[p2 + idx]) {
            if (++run >= need) { res = idx + 1u - need; break; }
          } else {
            run = 0;
          }
        }
        x = res;
        break;
      }
      case AIR_STRCPY: {
        size_t dp = (size_t)a, sp = (size_t)rhs;
        for (;;) {
          if (dp >= guest_bytes || sp >= guest_bytes) {
            status = AIR_INTERPRET_MEMORY_BOUNDS; goto done;
          }
          uint8_t ch = guest[sp++];
          guest[dp] = ch;
          if (!ch) break;
          dp++;
        }
        x = (uint64_t)dp;
        break;
      }
      case AIR_BLIT_KEY8: {
        size_t dp = (size_t)a, sp = (size_t)rhs, len = (size_t)scratch[v->c - b->start];
        if (dp > guest_bytes || guest_bytes - dp < len ||
            sp > guest_bytes || guest_bytes - sp < len) {
          status = AIR_INTERPRET_MEMORY_BOUNDS; goto done;
        }
        uint8_t key = (uint8_t)(v->imm & 0xffu);
        for (size_t idx = 0; idx < len; idx++) {
          uint8_t ch = guest[sp + idx];
          if (ch != key) guest[dp + idx] = ch;
        }
        x = a;
        break;
      }
      case AIR_BYTE_SCAN_LUT: {
        size_t sp = (size_t)a, lp = (size_t)rhs;
        if (lp > guest_bytes || guest_bytes - lp < 256u) {
          status = AIR_INTERPRET_MEMORY_BOUNDS; goto done;
        }
        for (;;) {
          if (sp >= guest_bytes) { status = AIR_INTERPRET_MEMORY_BOUNDS; goto done; }
          if (guest[lp + guest[sp]]) break;
          sp++;
        }
        x = (uint64_t)sp;
        break;
      }
      case AIR_SDIV: case AIR_SMOD:
        if (!rhs) { status = AIR_INTERPRET_DIV_BY_ZERO; goto done; }
        x = air_scalar_signed_divrem(v->op, a, rhs);
        break;
      case AIR_UDIV:
        if (!rhs) { status = AIR_INTERPRET_DIV_BY_ZERO; goto done; }
        x = a / rhs;
        break;
      case AIR_UMOD:
        if (!rhs) { status = AIR_INTERPRET_DIV_BY_ZERO; goto done; }
        x = a % rhs;
        break;
      case AIR_SELECT: x = a ? rhs : scratch[v->c - b->start]; break;
      case AIR_ICMP: x = air_fold_icmp((AirCc)v->aux, a, rhs); break;
      case AIR_ZERO: case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
        air_fold_un(v->op, v->aux, a, &x);
        break;
      default:
        /* air_scalar_validate restricts this case to portable word binary ops. */
        x = air_fold_bin(v->op, a, rhs);
        break;
      }
      scratch[i - b->start] = x;
    }

    if (!fuel) { status = AIR_INTERPRET_FUEL_EXHAUSTED; goto done; }
    --fuel;
    switch (b->exit) {
    case AIR_RET: *result = scratch[b->result - b->start]; goto done;
    case AIR_TRAP: status = AIR_INTERPRET_TRAP; goto done;
    case AIR_JNZ: k = scratch[b->result - b->start] ? b->target : air_jnz_false(b, k); break;
    case AIR_JMP: k = b->target; break;
    case AIR_NEXT: ++k; break;
    default: status = AIR_INTERPRET_UNSUPPORTED; goto done;
    }
  }

done:
  free(guest);
  free(slots);
  free(scratch);
  return status;
}

AirInterpretStatus air_interpret_memory(const AirFunction *f,
                                        const uint64_t *args, size_t argc,
                                        uint64_t fuel, size_t guest_bytes,
                                        uint64_t *result) {
  return air_interpret_memory_impl(f, args, argc, fuel, guest_bytes, result, 1);
}

AirInterpretStatus air_interpret_memory_prevalidated(const AirFunction *f,
                                                     const uint64_t *args, size_t argc,
                                                     uint64_t fuel, size_t guest_bytes,
                                                     uint64_t *result) {
  return air_interpret_memory_impl(f, args, argc, fuel, guest_bytes, result, 0);
}

AirInterpretStatus air_interpret_scalar(const AirFunction *f,
                                        const uint64_t *args, size_t argc,
                                        uint64_t fuel, uint64_t *result) {
  return air_interpret_memory(f, args, argc, fuel, 0, result);
}

const char *air_interpret_status_name(AirInterpretStatus status) {
  switch (status) {
  case AIR_INTERPRET_OK: return "ok";
  case AIR_INTERPRET_INVALID: return "invalid";
  case AIR_INTERPRET_UNSUPPORTED: return "unsupported";
  case AIR_INTERPRET_NO_MEMORY: return "no-memory";
  case AIR_INTERPRET_FUEL_EXHAUSTED: return "fuel-exhausted";
  case AIR_INTERPRET_TRAP: return "trap";
  case AIR_INTERPRET_UNINITIALIZED: return "uninitialized";
  case AIR_INTERPRET_MEMORY_BOUNDS: return "memory-bounds";
  case AIR_INTERPRET_CALL_DEPTH: return "call-depth";
  case AIR_INTERPRET_DIV_BY_ZERO: return "div-by-zero";
  case AIR_INTERPRET_UNWIND: return "unwind";
  case AIR_INTERPRET_HOST_ERROR: return "host-error";
  default: return "unknown";
  }
}
