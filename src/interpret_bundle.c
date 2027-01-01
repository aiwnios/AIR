#include "interpret_bundle_private.h"
#include "scalar_profile.h"
#include "air/block_ir.h"
#include <stdlib.h>
#include <string.h>

static int word_type(AirType t) { return t == AIR_I64 || t == AIR_U64; }
static int scalar_type(AirType t) { return word_type(t) || t == AIR_BOOL; }

static int bundle_scalar_op(AirOp op) {
  switch (op) {
  case AIR_NOP: case AIR_ARG: case AIR_IMM: case AIR_COPY:
  case AIR_VGET: case AIR_VSET: case AIR_ZERO: case AIR_NEG: case AIR_BNOT:
  case AIR_SEXT: case AIR_ZEXT:
  case AIR_ADD: case AIR_SUB: case AIR_MUL:
  case AIR_SDIV: case AIR_SMOD: case AIR_UDIV: case AIR_UMOD:
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR:
  case AIR_SAR: case AIR_ICMP: case AIR_SELECT:
  case AIR_CALL:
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

static AirInterpretStatus validate_call_record(const AirFunction *f,
                                               const AirCall *c,
                                               const AirScalarBundleFn *funcs,
                                               size_t count) {
  if (c->is_short != 1) return AIR_INTERPRET_UNSUPPORTED;
  if (c->ret_f64 || c->is_vararg || c->has_vargc_val ||
      c->frame_read_only || c->is_self_tail || c->is_sibling_tail ||
      c->vargc_imm || c->vargc_val || c->sysv_ret_abi || c->sysv_ret_offset ||
      c->x64_skip_rax_setup || c->x64_ms_abi || c->x64_tls_gd ||
      c->tls_gd_data_idx || c->vararg_fixed)
    return AIR_INTERPRET_UNSUPPORTED;
  if (c->short_data_idx < 0 || (size_t)c->short_data_idx >= count)
    return AIR_INTERPRET_INVALID;
  if (c->arg_start > f->ncall_args || c->nargs > f->ncall_args - c->arg_start)
    return AIR_INTERPRET_INVALID;
  const AirScalarBundleFn *target = &funcs[c->short_data_idx];
  if (c->nargs != target->function->argc)
    return AIR_INTERPRET_INVALID;
  for (unsigned j = 0; j < c->nargs; ++j) {
    const AirCallArg *ca = &f->call_args[c->arg_start + j];
    if (ca->is_f64 || ca->on_stack.size || ca->on_stack.align)
      return AIR_INTERPRET_UNSUPPORTED;
    if (ca->val >= f->nv) return AIR_INTERPRET_INVALID;
    const AirValue *av = &f->v[ca->val];
    if (!has_result(av) || av->type != target->arg_types[j])
      return AIR_INTERPRET_INVALID;
  }
  return AIR_INTERPRET_OK;
}

static AirInterpretStatus validate_operands(const AirScalarBundleFn *fn_desc,
                                            const AirValue *v,
                                            const AirScalarBundleFn *funcs,
                                            size_t count) {
  const AirFunction *f = fn_desc->function;
  if (v->op == AIR_CALL) {
    if (v->a || v->b || v->c || v->imm) return AIR_INTERPRET_INVALID;
    const AirCall *c = &f->calls[v->aux];
    AirInterpretStatus st = validate_call_record(f, c, funcs, count);
    if (st != AIR_INTERPRET_OK) return st;
    if (v->type != funcs[c->short_data_idx].ret_type)
      return AIR_INTERPRET_INVALID;
    return AIR_INTERPRET_OK;
  }

  int n = air_mode_arity(v->op, v->aux);
  const AirValue *a = n > 0 ? &f->v[v->a] : NULL;
  const AirValue *b = n > 1 ? &f->v[v->b] : NULL;
  const AirValue *c = n > 2 ? &f->v[v->c] : NULL;
  if ((a && !has_result(a)) || (b && !has_result(b)) || (c && !has_result(c)))
    return AIR_INTERPRET_INVALID;

  int ok = 0;
  switch (v->op) {
  case AIR_ARG:
    ok = v->type == fn_desc->arg_types[v->imm];
    break;
  case AIR_IMM:
    ok = v->type != AIR_BOOL || v->imm <= 1;
    break;
  case AIR_NOP:
    ok = 1;
    break;
  case AIR_COPY:
    ok = v->type == a->type || (word_type(v->type) && word_type(a->type));
    break;
  case AIR_VGET:
    ok = v->type == f->vars[v->imm].type;
    break;
  case AIR_VSET:
    ok = v->type == f->vars[v->imm].type && v->type == a->type;
    break;
  case AIR_ZERO:
    ok = 1;
    break;
  case AIR_ICMP:
    ok = (word_type(a->type) && word_type(b->type)) ||
         (a->type == AIR_BOOL && b->type == AIR_BOOL &&
          (v->aux == AIR_CC_EQ || v->aux == AIR_CC_NE));
    break;
  case AIR_AND: case AIR_OR: case AIR_XOR:
    ok = v->type == AIR_BOOL ? (a->type == AIR_BOOL && b->type == AIR_BOOL)
                             : (word_type(a->type) && word_type(b->type));
    break;
  case AIR_SELECT:
    ok = v->type == AIR_BOOL ? (b->type == AIR_BOOL && c->type == AIR_BOOL)
                             : (word_type(b->type) && word_type(c->type));
    break;
  case AIR_SEXT: case AIR_ZEXT:
    ok = word_type(v->type) && word_type(a->type) &&
         (v->aux == 1 || v->aux == 2 || v->aux == 4);
    break;
  default:
    ok = word_type(v->type) && word_type(a->type) && (!b || word_type(b->type));
    break;
  }
  return ok ? AIR_INTERPRET_OK : AIR_INTERPRET_INVALID;
}

static AirInterpretStatus validate_function_structure(const AirScalarBundleFn *desc) {
  const AirFunction *f = desc ? desc->function : NULL;
  if (!f || !f->nb || f->nb > AIR_MAX_BLOCKS || f->nv > AIR_MAX_VALUES ||
      f->nvars > AIR_MAX_VALUES || f->argc > AIR_SCALAR_BUNDLE_MAX_ARGS ||
      f->ncalls > AIR_SCALAR_BUNDLE_MAX_CALLS ||
      f->ncall_args > AIR_SCALAR_BUNDLE_MAX_CALL_ARGS ||
      !f->block || (f->nv && !f->v) || (f->nvars && !f->vars) ||
      (f->ncalls && !f->calls) || (f->ncall_args && !f->call_args) ||
      (f->argc && !desc->arg_types))
    return AIR_INTERPRET_INVALID;

  if ((unsigned)desc->ret_type >= AIR_TYPE_COUNT) return AIR_INTERPRET_INVALID;
  if (!scalar_type(desc->ret_type)) return AIR_INTERPRET_UNSUPPORTED;

  for (unsigned i = 0; i < f->argc; ++i) {
    if ((unsigned)desc->arg_types[i] >= AIR_TYPE_COUNT) return AIR_INTERPRET_INVALID;
    if (!scalar_type(desc->arg_types[i])) return AIR_INTERPRET_UNSUPPORTED;
  }

  if (f->ret_f64 || f->sysv_ret_abi || f->is_vararg || f->param_stack ||
      f->nasms || f->npins || f->nswitches || f->nswitch_cases ||
      f->frame_size || f->neg_span || f->extra_frame ||
      f->has_setjmp || f->x64_gnu_setjmp || f->is_aot ||
      f->bc_base || f->bc_span || f->bc_shadow || f->bc_fail_fn ||
      f->x64_cfi || f->x64_debug || f->x64_place_raw)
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
    if (v->symbol_kind != AIR_SYMBOL_NONE || v->symbol_id)
      return AIR_INTERPRET_UNSUPPORTED;
    if (!scalar_type(v->type) || !bundle_scalar_op(v->op))
      return AIR_INTERPRET_UNSUPPORTED;
  }

  for (unsigned k = 0; k < f->nb; ++k) {
    if ((unsigned)f->block[k].exit >= AIR_EXIT_COUNT) return AIR_INTERPRET_INVALID;
    if (!scalar_exit(f->block[k].exit)) return AIR_INTERPRET_UNSUPPORTED;
  }

  if (!air_valid(f)) return AIR_INTERPRET_INVALID;
  return AIR_INTERPRET_OK;
}

static void *alloc_array(size_t count, size_t width) {
  return count && count <= SIZE_MAX / width ? calloc(count, width) : NULL;
}

void air_scalar_bundle_free(AirScalarBundle *bundle) {
  if (!bundle) return;
  if (bundle->funcs) {
    for (size_t i = 0; i < bundle->nfuncs; ++i) {
      AirFunction *f = &bundle->funcs[i].fn;
      free(f->v);
      free(f->block);
      free(f->vars);
      free(f->calls);
      free(f->call_args);
      free(bundle->funcs[i].arg_types);
    }
    free(bundle->funcs);
  }
  free(bundle);
}

AirScalarBundle *air_scalar_bundle_create(const AirScalarBundleFn *functions,
                                          size_t count,
                                          AirInterpretStatus *error) {
  if (error) *error = AIR_INTERPRET_OK;
  if (!functions || !count || count > AIR_SCALAR_BUNDLE_MAX_FUNCS) {
    if (error) *error = AIR_INTERPRET_INVALID;
    return NULL;
  }

  /* Bound aggregate validation/copying and per-frame backing allocations,
   * not just the number of frames. Check record counts before reading IR. */
  unsigned room = AIR_SCALAR_BUNDLE_MAX_RECORDS;
  for (size_t fi = 0; fi < count; ++fi) {
    const AirFunction *f = functions[fi].function;
    if (!f) {
      if (error) *error = AIR_INTERPRET_INVALID;
      return NULL;
    }
    const unsigned counts[] = {f->nv, f->nb, f->nvars, f->ncalls, f->ncall_args, f->argc};
    for (size_t k = 0; k < sizeof counts / sizeof counts[0]; ++k) {
      if (counts[k] > room) {
        if (error) *error = AIR_INTERPRET_INVALID;
        return NULL;
      }
      room -= counts[k];
    }
  }

  /* Pass 1: validate every function's signature and IR structure. */
  for (size_t fi = 0; fi < count; ++fi) {
    AirInterpretStatus st = validate_function_structure(&functions[fi]);
    if (st != AIR_INTERPRET_OK) {
      if (error) *error = st;
      return NULL;
    }
  }

  /* Pass 2: validate all call records, operand types, and return types across the bundle. */
  for (size_t fi = 0; fi < count; ++fi) {
    const AirFunction *f = functions[fi].function;
    for (unsigned ci = 0; ci < f->ncalls; ++ci) {
      AirInterpretStatus st = validate_call_record(f, &f->calls[ci], functions, count);
      if (st != AIR_INTERPRET_OK) {
        if (error) *error = st;
        return NULL;
      }
    }
    for (unsigned i = 0; i < f->nv; ++i) {
      AirInterpretStatus st = validate_operands(&functions[fi], &f->v[i], functions, count);
      if (st != AIR_INTERPRET_OK) {
        if (error) *error = st;
        return NULL;
      }
    }
    for (unsigned k = 0; k < f->nb; ++k) {
      const AirBlock *b = &f->block[k];
      if (air_exit_has_value(b->exit) && !has_result(&f->v[b->result])) {
        if (error) *error = AIR_INTERPRET_INVALID;
        return NULL;
      }
      if (b->exit == AIR_RET && f->v[b->result].type != functions[fi].ret_type) {
        if (error) *error = AIR_INTERPRET_INVALID;
        return NULL;
      }
    }
  }

  /* Deep-copy into an owned immutable bundle. */
  AirScalarBundle *bundle = calloc(1, sizeof *bundle);
  if (!bundle) {
    if (error) *error = AIR_INTERPRET_NO_MEMORY;
    return NULL;
  }
  bundle->funcs = alloc_array(count, sizeof *bundle->funcs);
  if (!bundle->funcs) {
    free(bundle);
    if (error) *error = AIR_INTERPRET_NO_MEMORY;
    return NULL;
  }
  bundle->nfuncs = count;

  for (size_t fi = 0; fi < count; ++fi) {
    const AirFunction *src = functions[fi].function;
    BundleFunction *dst = &bundle->funcs[fi];
    AirFunction *df = &dst->fn;
    dst->ret_type = functions[fi].ret_type;
    df->argc = df->param_cap = src->argc;
    df->nv = df->vcap = src->nv;
    df->nb = df->bcap = src->nb;
    df->nvars = df->varcap = src->nvars;
    df->ncalls = df->callcap = src->ncalls;
    df->ncall_args = df->call_argcap = src->ncall_args;

    dst->arg_types = alloc_array(src->argc, sizeof *dst->arg_types);
    df->v = alloc_array(src->nv, sizeof *df->v);
    df->block = alloc_array(src->nb, sizeof *df->block);
    df->vars = alloc_array(src->nvars, sizeof *df->vars);
    df->calls = alloc_array(src->ncalls, sizeof *df->calls);
    df->call_args = alloc_array(src->ncall_args, sizeof *df->call_args);

    if ((src->argc && !dst->arg_types) || (src->nv && !df->v) || !df->block ||
        (src->nvars && !df->vars) || (src->ncalls && !df->calls) ||
        (src->ncall_args && !df->call_args)) {
      air_scalar_bundle_free(bundle);
      if (error) *error = AIR_INTERPRET_NO_MEMORY;
      return NULL;
    }

    if (src->argc)
      memcpy(dst->arg_types, functions[fi].arg_types, src->argc * sizeof *dst->arg_types);

    for (unsigned i = 0; i < src->nv; ++i) {
      const AirValue *v = &src->v[i];
      df->v[i] = (AirValue){
        .op = v->op, .type = v->type,
        .a = v->a, .b = v->b, .c = v->c,
        .aux = v->aux, .imm = v->imm
      };
    }

    unsigned max_local = 0;
    for (unsigned k = 0; k < src->nb; ++k) {
      const AirBlock *b = &src->block[k];
      df->block[k] = (AirBlock){
        .start = b->start, .end = b->end, .exit = b->exit,
        .result = air_exit_has_value(b->exit) ? b->result : 0,
        .target = (b->exit == AIR_JMP || b->exit == AIR_JNZ) ? b->target : 0,
        .target_false = (b->exit == AIR_JNZ && (b->flags & AIR_BLOCK_EXPLICIT_FALSE)) ? b->target_false : 0,
        .flags = (b->exit == AIR_JNZ) ? b->flags : 0
      };
      unsigned local = b->end - b->start;
      if (local > max_local) max_local = local;
    }
    dst->max_local = max_local;

    for (unsigned i = 0; i < src->nvars; ++i)
      df->vars[i] = (AirVar){.type = src->vars[i].type};

    for (unsigned i = 0; i < src->ncalls; ++i) {
      const AirCall *c = &src->calls[i];
      df->calls[i] = (AirCall){
        .arg_start = c->arg_start,
        .nargs = c->nargs,
        .is_short = 1,
        .short_data_idx = c->short_data_idx
      };
    }

    for (unsigned i = 0; i < src->ncall_args; ++i)
      df->call_args[i] = (AirCallArg){.val = src->call_args[i].val};
  }

  return bundle;
}

typedef struct {
  uint64_t word;
  unsigned initialized:1;
} BundleSlot;

typedef struct {
  unsigned fn_idx;
  unsigned block_idx;
  unsigned next_val;
  unsigned call_dst;
  uint64_t *args;
  uint64_t *scratch;
  BundleSlot *slots;
} CallFrame;

static int frame_init(CallFrame *fr, const BundleFunction *bf, unsigned fn_idx) {
  const AirFunction *f = &bf->fn;
  *fr = (CallFrame){
    .fn_idx = fn_idx,
    .block_idx = 0,
    .next_val = f->block[0].start,
    .call_dst = 0
  };
  fr->args = alloc_array(f->argc, sizeof *fr->args);
  fr->scratch = alloc_array(bf->max_local, sizeof *fr->scratch);
  fr->slots = alloc_array(f->nvars, sizeof *fr->slots);
  if ((f->argc && !fr->args) || (bf->max_local && !fr->scratch) ||
      (f->nvars && !fr->slots)) {
    free(fr->args);
    free(fr->scratch);
    free(fr->slots);
    *fr = (CallFrame){0};
    return 0;
  }
  return 1;
}

static void frame_dispose(CallFrame *fr) {
  free(fr->args);
  free(fr->scratch);
  free(fr->slots);
  *fr = (CallFrame){0};
}

AirInterpretStatus air_scalar_bundle_run(const AirScalarBundle *bundle,
                                         unsigned entry,
                                         const uint64_t *args, size_t argc,
                                         uint64_t fuel, unsigned max_depth,
                                         uint64_t *result,
                                         uint64_t *fuel_used) {
  if (!bundle || !result || result == fuel_used || entry >= bundle->nfuncs ||
      !max_depth || max_depth > AIR_SCALAR_BUNDLE_MAX_DEPTH)
    return AIR_INTERPRET_INVALID;

  const BundleFunction *ef = &bundle->funcs[entry];
  if (argc != ef->fn.argc || (argc && !args))
    return AIR_INTERPRET_INVALID;
  for (size_t j = 0; j < argc; ++j)
    if (ef->arg_types[j] == AIR_BOOL && args[j] > 1)
      return AIR_INTERPRET_INVALID;
  if (!fuel) return AIR_INTERPRET_FUEL_EXHAUSTED;

  CallFrame *frames = calloc(max_depth, sizeof *frames);
  if (!frames) return AIR_INTERPRET_NO_MEMORY;

  AirInterpretStatus status = AIR_INTERPRET_OK;
  unsigned depth = 0;
  if (!frame_init(&frames[0], ef, entry)) {
    status = AIR_INTERPRET_NO_MEMORY;
    goto done;
  }
  if (argc) memcpy(frames[0].args, args, argc * sizeof *args);
  depth = 1;

  uint64_t remaining = fuel;
  while (depth > 0) {
    CallFrame *fr = &frames[depth - 1];
    const AirFunction *f = &bundle->funcs[fr->fn_idx].fn;
    const AirBlock *b = &f->block[fr->block_idx];
    int called = 0;

    for (unsigned i = fr->next_val; i < b->end; ++i) {
      if (!remaining) { status = AIR_INTERPRET_FUEL_EXHAUSTED; goto done; }
      --remaining;
      const AirValue *v = &f->v[i];

      if (v->op == AIR_CALL) {
        fr->next_val = i + 1;
        fr->call_dst = i - b->start;
        if (depth >= max_depth) { status = AIR_INTERPRET_CALL_DEPTH; goto done; }
        const AirCall *c = &f->calls[v->aux];
        unsigned callee_idx = (unsigned)c->short_data_idx;
        const BundleFunction *callee = &bundle->funcs[callee_idx];
        if (!frame_init(&frames[depth], callee, callee_idx)) {
          status = AIR_INTERPRET_NO_MEMORY;
          goto done;
        }
        for (unsigned j = 0; j < c->nargs; ++j)
          frames[depth].args[j] = fr->scratch[f->call_args[c->arg_start + j].val - b->start];
        ++depth;
        called = 1;
        break;
      }

      int n = air_mode_arity(v->op, v->aux);
      uint64_t a = n > 0 ? fr->scratch[v->a - b->start] : 0;
      uint64_t rhs = n > 1 ? fr->scratch[v->b - b->start] : 0;
      uint64_t x = 0;
      switch (v->op) {
      case AIR_NOP: break;
      case AIR_ARG: x = fr->args[v->imm]; break;
      case AIR_IMM: x = v->imm; break;
      case AIR_COPY: x = a; break;
      case AIR_VGET:
        if (!fr->slots[v->imm].initialized) {
          status = AIR_INTERPRET_UNINITIALIZED;
          goto done;
        }
        x = fr->slots[v->imm].word;
        break;
      case AIR_VSET:
        fr->slots[v->imm].word = a;
        fr->slots[v->imm].initialized = 1;
        break;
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
      case AIR_SELECT: x = a ? rhs : fr->scratch[v->c - b->start]; break;
      case AIR_ICMP: x = air_fold_icmp((AirCc)v->aux, a, rhs); break;
      case AIR_ZERO: case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
        air_fold_un(v->op, v->aux, a, &x);
        break;
      default:
        x = air_fold_bin(v->op, a, rhs);
        break;
      }
      fr->scratch[i - b->start] = x;
      fr->next_val = i + 1;
    }

    if (called) continue;

    if (!remaining) { status = AIR_INTERPRET_FUEL_EXHAUSTED; goto done; }
    --remaining;
    switch (b->exit) {
    case AIR_RET: {
      uint64_t ret_val = fr->scratch[b->result - b->start];
      frame_dispose(fr);
      --depth;
      if (depth == 0) {
        *result = ret_val;
        if (fuel_used) *fuel_used = fuel - remaining;
        status = AIR_INTERPRET_OK;
        goto done;
      }
      CallFrame *caller = &frames[depth - 1];
      caller->scratch[caller->call_dst] = ret_val;
      break;
    }
    case AIR_TRAP:
      status = AIR_INTERPRET_TRAP;
      goto done;
    case AIR_JNZ:
      fr->block_idx = fr->scratch[b->result - b->start] ? b->target : air_jnz_false(b, fr->block_idx);
      fr->next_val = f->block[fr->block_idx].start;
      break;
    case AIR_JMP:
      fr->block_idx = b->target;
      fr->next_val = f->block[fr->block_idx].start;
      break;
    case AIR_NEXT:
      ++fr->block_idx;
      fr->next_val = f->block[fr->block_idx].start;
      break;
    default:
      status = AIR_INTERPRET_UNSUPPORTED;
      goto done;
    }
  }

done:
  for (unsigned d = 0; d < depth; ++d) frame_dispose(&frames[d]);
  free(frames);
  return status;
}

size_t air_scalar_bundle_func_count(const AirScalarBundle *bundle) {
  return bundle ? bundle->nfuncs : 0;
}

int air_scalar_bundle_get_func(const AirScalarBundle *bundle, size_t index,
                               AirScalarBundleFn *out) {
  if (!bundle || !out || index >= bundle->nfuncs) return 0;
  const BundleFunction *bf = &bundle->funcs[index];
  *out = (AirScalarBundleFn){
    .function = &bf->fn,
    .arg_types = bf->arg_types,
    .ret_type = bf->ret_type
  };
  return 1;
}
