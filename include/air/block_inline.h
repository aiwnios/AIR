/* Bounded leaf inlining (integer and F64). No symbol resolution or code-address
 * cache: the caller must establish that a template is for this exact live callee. */
#pragma once
#include "block_ir.h"

#define AIR_HAVE_INLINE_CALL_FREE 1

#ifdef __e2k__
/* E2K-v5 has 128 KiB L1I (256-byte lines), 6-wide VLIW, and ~20-cycle guest
 * call/return overhead, so aggressive leaf inlining pays off far more than
 * on OoO x86/ARM. */
enum { AIR_INLINE_VALUES = 24, AIR_INLINE_SOURCE_VALUES = 64,
       AIR_INLINE_ARGS = 8, AIR_INLINE_CALLER_VALUES = 2048 };
#else
enum { AIR_INLINE_VALUES = 8, AIR_INLINE_SOURCE_VALUES = 32,
       AIR_INLINE_ARGS = 4, AIR_INLINE_CALLER_VALUES = 512 };
#endif

typedef struct {
  AirValue value[AIR_INLINE_VALUES];
  unsigned n, argc, result;
} AirInlineLeaf;

static inline int air_inline_pure(const AirValue *v) {
  switch (v->op) {
  case AIR_IMM: case AIR_COPY:
  case AIR_ZERO: case AIR_NEG: case AIR_BNOT:
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
  case AIR_AND: case AIR_OR: case AIR_XOR:
  case AIR_SHL: case AIR_SHR: case AIR_SAR: case AIR_SELECT:
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
  case AIR_FNEG: case AIR_FABS:
  case AIR_I2F: case AIR_U2F:
  case AIR_BITCAST_I2F: case AIR_BITCAST_F2I:
    return 1;
  case AIR_ICMP:
    return (unsigned)v->aux <= AIR_CC_UGE;
  case AIR_FCMP:
    return (unsigned)v->aux < AIR_CC_ULT;
  case AIR_SEXT: case AIR_ZEXT:
    return v->aux == 1 || v->aux == 2 || v->aux == 4;
  default:
    return 0;
  }
}

/* Only ordinary integer or F64 reads through a pointer argument or that pointer
 * plus a constant byte offset. Never classify these as pure: a branch
 * must not speculate a read, and a discarded result must keep the load. */
static inline int air_inline_reference_load(const AirValue *v,
                                             const AirValue *prefix, unsigned n) {
  unsigned width = (unsigned)v->aux & 15u;
  int is_f64 = v->type == AIR_F64;
  if (v->op != AIR_LOAD || v->a >= n) return 0;
  if (is_f64) {
    if (v->aux != (32 | 8)) return 0;
  } else if (((unsigned)v->aux & ~31u) ||
             (width != 1 && width != 2 && width != 4 && width != 8) ||
             !air_int_width(v->type)) {
    return 0;
  }
  const AirValue *addr = &prefix[v->a];
  if (air_int_width(addr->type) != 64) return 0;
  if (addr->op == AIR_ARG) return 1;
  if (addr->op != AIR_ADD || addr->a >= v->a || addr->b >= v->a) return 0;
  const AirValue *a = &prefix[addr->a], *b = &prefix[addr->b];
  return air_int_width(a->type) == 64 && air_int_width(b->type) == 64 &&
      ((a->op == AIR_ARG && b->op == AIR_IMM) ||
       (b->op == AIR_ARG && a->op == AIR_IMM));
}

/* Keep the existing value budget. Match bounded, forward-only return trees
 * rather than cloning general control flow. Every speculated arm must pass
 * the same nontrapping integer allowlist as the straight-line case. */
enum { AIR_INLINE_BLOCKS = 8, AIR_INLINE_BRANCHES = 2 };
typedef struct {
  AirInlineLeaf leaf;
  unsigned ids[AIR_INLINE_SOURCE_VALUES];
  struct { int64_t off; unsigned value; } homes[AIR_INLINE_ARGS];
  struct { uint64_t var; unsigned value; } vhomes[AIR_INLINE_ARGS];
  unsigned nhome, nvhome, visited, branches, post_splice;
  int word_temps; /* checked lazily only for a store the argument-home rule rejects */
} AirInlineExtract;

/* A frontend can leave scalar expression temporaries in private virtual
 * slots. In one straight-line word-only leaf their bindings are just SSA
 * names. Prove the whole body (bounded upstream by AIR_INLINE_SOURCE_VALUES)
 * before dropping any such stores: no frame/pointer accesses, calls, FP,
 * narrow conversions, or conditional reaching definitions. */
static inline int air_inline_word_temps(const AirFunction *f) {
  if (f->nb != 1 || f->block[0].exit != AIR_RET || f->ret_f64 || f->sysv_ret_abi ||
      f->has_setjmp || f->x64_gnu_setjmp || f->frame_size || f->neg_span) return 0;
  for (unsigned j = 0; j < f->argc; ++j)
    if ((f->param_f64 && f->param_f64[j]) ||
        (f->param_stack && f->param_stack[j].size)) return 0;
  for (unsigned j = 0; j < f->nv; ++j) {
    const AirValue *v = &f->v[j];
    if (v->op == AIR_NOP) continue;
    if ((v->type != AIR_I64 && v->type != AIR_U64) || v->aux) return 0;
    switch (v->op) {
    case AIR_ARG: case AIR_IMM: break;
    case AIR_VGET: case AIR_VSET:
      if (!f->vars || v->imm >= f->nvars || f->vars[v->imm].type != v->type ||
          (v->op == AIR_VSET && f->v[v->a].type != v->type)) return 0;
      break;
    case AIR_COPY: case AIR_NEG: case AIR_BNOT:
      if (f->v[v->a].type != v->type) return 0;
      break;
    case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR: case AIR_XOR:
      if (f->v[v->a].type != v->type || f->v[v->b].type != v->type) return 0;
      break;
    default: return 0;
    }
  }
  return 1;
}

/* AIR has block-local SSA and this extractor admits at most AIR_INLINE_SOURCE_VALUES
 * source values. Work backward in one 64-bit word to avoid charging dead definitions.
 * Keep dependencies of argument homes, which may be read by either arm. */
static inline uint64_t air_inline_block_live(const AirFunction *f, const AirBlock *b) {
  uint64_t live = (b->exit == AIR_RET || b->exit == AIR_JNZ)
                    ? UINT64_C(1) << b->result : 0;
  for (unsigned i = b->end; i-- > b->start;) {
    const AirValue *v = &f->v[i];
    if (!(live & (UINT64_C(1) << i)) && v->op != AIR_STORE && v->op != AIR_VSET) continue;
    int arity = air_arity(v->op);
    if (arity >= 1) live |= UINT64_C(1) << v->a;
    if (arity >= 2) live |= UINT64_C(1) << v->b;
    if (arity == 3) live |= UINT64_C(1) << v->c;
  }
  return live;
}

static inline unsigned air_inline_extract_block(const AirFunction *f,
                                               AirInlineExtract *ctx, unsigned k,
                                               unsigned depth) {
  /* Reject joins and runaway recursion: this keeps the flattened cost bounded
   * and independent of path count. The caller already checked block indices. */
  unsigned bit = 1u << k;
  if (depth >= AIR_INLINE_BLOCKS || (ctx->visited & bit)) return UINT32_MAX;
  ctx->visited |= bit;
  AirInlineLeaf *leaf = &ctx->leaf;
  unsigned *ids = ctx->ids;
  const AirBlock *b = &f->block[k];
  uint64_t needed = ctx->post_splice || f->block[0].exit != AIR_RET
                      ? air_inline_block_live(f, b) : 0;
  uint64_t live = f->block[0].exit == AIR_RET ? ~UINT64_C(0) : needed;
  for (unsigned i = b->start; i < b->end; i++) {
    AirValue v = f->v[i];
    ids[i] = UINT32_MAX;
    if (v.op == AIR_NOP || v.op == AIR_FRAME_ADDR) continue;
    /* A direct-call target may remain in AIR as an unused address literal
     * after the call is replaced. This excludes live addresses and does
     * not discard any actual relocation from the original function. */
    if (ctx->post_splice && v.op == AIR_SHORT_ADDR &&
        !(needed & (UINT64_C(1) << i))) continue;
    if (v.type == AIR_F32 || (ctx->post_splice && !air_int_width(v.type)))
      return UINT32_MAX;
    if (v.op == AIR_ARG && f->param_f64 && !!f->param_f64[v.imm] != (v.type == AIR_F64))
      return UINT32_MAX;
    /* Argument homes may be read in branches. Computed or reassigned
     * words need the stronger straight-line, callee-private proof. */
    if (v.op == AIR_VSET || v.op == AIR_VGET) {
      unsigned j = 0;
      while (j < ctx->nvhome && ctx->vhomes[j].var != v.imm) j++;
      if (v.op == AIR_VGET) {
        if (j == ctx->nvhome || leaf->value[ctx->vhomes[j].value].type != v.type)
          return UINT32_MAX;
        ids[i] = ctx->vhomes[j].value;
      } else {
        unsigned src = ids[v.a];
        if (k || src == UINT32_MAX || (j == ctx->nvhome && j == AIR_INLINE_ARGS))
          return UINT32_MAX;
        if (j != ctx->nvhome || leaf->value[src].op != AIR_ARG) {
          /* Keep call-free wrapper extraction on its separately proven policy. */
          if (ctx->post_splice) return UINT32_MAX;
          if (!ctx->word_temps)
            ctx->word_temps = air_inline_word_temps(f) ? 1 : -1;
          if (ctx->word_temps < 0) return UINT32_MAX;
        }
        /* A later assignment only changes subsequent reads; prior reads
         * retain the old immutable value. No VSET is emitted in the caller. */
        if (j == ctx->nvhome) ctx->vhomes[ctx->nvhome++].var = v.imm;
        ctx->vhomes[j].value = src;
      }
      continue;
    }
    int ref_read = v.op == AIR_LOAD && f->v[v.a].op != AIR_FRAME_ADDR;
    if (ref_read && (ctx->post_splice || k || b->exit != AIR_RET)) return UINT32_MAX;
    if (v.op == AIR_STORE || (v.op == AIR_LOAD && !ref_read)) {
      const AirValue *addr = &f->v[v.a];
      int64_t off = (int64_t)addr->imm;
      int local = off >= -(int64_t)f->frame_size && off <= -8;
      int home = off >= 16 && off <= f->neg_span;
      int is_f64_mem = (v.op == AIR_LOAD ? v.type : f->v[v.b].type) == AIR_F64;
      int aux_ok = is_f64_mem ? (v.aux == (32 | 8)) : ((v.aux & ~16) == 8);
      if (addr->op != AIR_FRAME_ADDR || !aux_ok || (off & 7) ||
          !(local || home)) return UINT32_MAX;
      unsigned j = 0;
      while (j < ctx->nhome && ctx->homes[j].off != off) j++;
      if (v.op == AIR_LOAD) {
        if (j == ctx->nhome || leaf->value[ctx->homes[j].value].type != v.type) return UINT32_MAX;
        ids[i] = ctx->homes[j].value;
      } else {
        unsigned src = ids[v.b];
        if (k || j != ctx->nhome || ctx->nhome == AIR_INLINE_ARGS || src == UINT32_MAX ||
            leaf->value[src].op != AIR_ARG) return UINT32_MAX;
        ctx->homes[ctx->nhome].off = off;
        ctx->homes[ctx->nhome++].value = src;
      }
      continue;
    }
    if (v.op != AIR_ARG && !ref_read && !air_inline_pure(&v)) return UINT32_MAX;
    if (!(live & (UINT64_C(1) << i))) continue;
    /* Block-local SSA repeats arguments and literals on different arms.
     * Reuse their template IDs so those copies don't consume the budget. */
    if (ctx->branches && (v.op == AIR_ARG || v.op == AIR_IMM)) {
      for (unsigned j = 0; j < leaf->n; j++) {
        const AirValue *prev = &leaf->value[j];
        if (v.op == prev->op && v.type == prev->type && v.imm == prev->imm) {
          ids[i] = j;
          break;
        }
      }
      if (ids[i] != UINT32_MAX) continue;
    }
    if (leaf->n == AIR_INLINE_VALUES) return UINT32_MAX;
    int n = air_arity(v.op);
    if (n >= 1 && (v.a = ids[v.a]) == UINT32_MAX) return UINT32_MAX;
    if (n >= 2 && (v.b = ids[v.b]) == UINT32_MAX) return UINT32_MAX;
    if (n == 3 && (v.c = ids[v.c]) == UINT32_MAX) return UINT32_MAX;
    if (ref_read && !air_inline_reference_load(&v, leaf->value, leaf->n))
      return UINT32_MAX;
    leaf->value[leaf->n] = v;
    ids[i] = leaf->n++;
  }

  switch (b->exit) {
  case AIR_RET: {
    unsigned res = ids[b->result];
    if (res == UINT32_MAX || (leaf->value[res].type == AIR_F64) != !!f->ret_f64)
      return UINT32_MAX;
    return res;
  }
  case AIR_NEXT:
    return air_inline_extract_block(f, ctx, k + 1, depth + 1);
  case AIR_JMP:
    if (b->target <= k) return UINT32_MAX;
    return air_inline_extract_block(f, ctx, b->target, depth + 1);
  case AIR_JNZ: {
    unsigned cond = ids[b->result];
    unsigned ft = air_jnz_false(b, k);
    if (cond == UINT32_MAX || b->target <= k || ft <= k ||
        ++ctx->branches > AIR_INLINE_BRANCHES) return UINT32_MAX;
    if (b->target == ft) return air_inline_extract_block(f, ctx, ft, depth + 1);
    unsigned tv = air_inline_extract_block(f, ctx, b->target, depth + 1);
    if (tv == UINT32_MAX) return UINT32_MAX;
    unsigned fv = air_inline_extract_block(f, ctx, ft, depth + 1);
    if (fv == UINT32_MAX || leaf->value[tv].type != leaf->value[fv].type ||
        leaf->n == AIR_INLINE_VALUES) return UINT32_MAX;
    unsigned result = leaf->n++;
    leaf->value[result] = (AirValue){.op = AIR_SELECT, .type = leaf->value[tv].type,
                                    .a = cond, .b = tv, .c = fv};
    return result;
  }
  default:
    return UINT32_MAX;
  }
}

/* Only entry-block stores of incoming arguments to distinct aligned frame
 * slots are permitted. Loads may read those same private homes; straight-line
 * leaves may also read through pointer arguments. Frame addresses themselves
 * cannot escape into the flattened template. Call descriptors left behind
 * after a splice do not make a body call-bearing: reject every actual
 * CALL, including an unreachable one, rather than pruning that effect. */
static inline int air_inline_extract_impl(const AirFunction *f, AirInlineLeaf *out,
                                          unsigned post_splice) {
  if (!f->nb || f->nb > AIR_INLINE_BLOCKS || f->nv > AIR_INLINE_SOURCE_VALUES ||
      f->argc > AIR_INLINE_ARGS || f->is_vararg ||
      f->npins || f->nasms || f->extra_frame || f->bc_fail_fn ||
      ((post_splice || !f->skip_verify) && !air_valid(f)))
    return 0;
  AirInlineExtract ctx = {.leaf = {.argc = f->argc}, .post_splice = post_splice};
  /* A frontend may leave unreachable epilogue blocks after returns.
   * Reject label-address exposure rather than assuming no alternate entry. */
  for (unsigned i = 0; i < f->nv; i++)
    if (f->v[i].op == AIR_CALL || f->v[i].op == AIR_LADDR || air_mem_is_volatile(&f->v[i]) ||
        air_mem_has_unknown_mode(&f->v[i])) return 0;
  unsigned result = air_inline_extract_block(f, &ctx, 0, 0);
  if (result == UINT32_MAX) return 0;
  ctx.leaf.result = result;
  *out = ctx.leaf;
  return 1;
}

/* Preserve the ordinary leaf policy for existing users. Only a client
 * whose own binding proof accounts for prior call splices may opt in. */
static inline int air_inline_extract(const AirFunction *f, AirInlineLeaf *out) {
  return !f->ncalls && air_inline_extract_impl(f, out, 0);
}

static inline int air_inline_extract_call_free(const AirFunction *f, AirInlineLeaf *out) {
  return air_inline_extract_impl(f, out, 1);
}

/* Structural equality for already-proven templates, including their types
 * and every semantic operand (source lines and stale unused fields differ
 * after independent lowering). This does not resolve or validate a callee. */
static inline int air_inline_same_template(const AirInlineLeaf *a, const AirInlineLeaf *b) {
  if (a->n != b->n || a->argc != b->argc || a->result != b->result) return 0;
  for (unsigned i = 0; i < a->n; i++) {
    const AirValue *x = &a->value[i], *y = &b->value[i];
    if (x->op != y->op || x->type != y->type) return 0;
    int n = air_arity(x->op);
    if ((n >= 1 && x->a != y->a) || (n >= 2 && x->b != y->b) ||
        (n == 3 && x->c != y->c)) return 0;
    switch (x->op) {
    case AIR_ARG: case AIR_IMM:
      if (x->imm != y->imm) return 0;
      break;
    case AIR_ICMP: case AIR_FCMP: case AIR_SEXT: case AIR_ZEXT: case AIR_LOAD:
      if (x->aux != y->aux) return 0;
      break;
    default: break;
    }
  }
  return 1;
}

/* Narrow arguments/results and floating-point values need matching types,
 * because substitution also replaces the type seen by width legalization and
 * register allocation. Never alias AIR_F64/AIR_F32 with 64-bit integers. */
static inline int air_inline_types_fit(AirType a, AirType b) {
  if (a == b) return 1;
  if (air_is_float_type(a) || air_is_float_type(b)) return 0;
  unsigned aw = air_int_width(a), bw = air_int_width(b);
  return (!aw || aw == 64) && (!bw || bw == 64);
}

/* Scale the caller's value budget using PGO call-site hotness when supplied.
 * Cold sites (0 executions inside a non-zero-entry function) decline inlining
 * to avoid code bloat; hot sites scale up to 2x (capped at 2048). */
static inline unsigned air_inline_pgo_budget(const AirFunction *f,
                                             unsigned block,
                                             unsigned base_limit) {
  if (!f->block_counts || block >= f->nb) return base_limit;
  uint32_t site = f->block_counts[block];
  uint32_t entry = f->block_counts[0];
  if (entry > 0 && site == 0) return 0;
  if (site >= 16 && site > entry) {
    unsigned scaled = base_limit <= 1024 ? base_limit * 2 : 2048;
    return scaled > 2048 ? 2048 : scaled;
  }
  return base_limit;
}

/* Insert already-validated values immediately before at, keeping block
 * boundaries and the otherwise non-arity call metadata in sync. Inserted
 * operands refer to the final IDs; the client replaces the old value. */
static inline int air_inline_insert_values(AirFunction *f,unsigned block,
    unsigned at,const AirValue *add,unsigned count) {
  if (!count) return 1;
  if (f->vcap < f->nv + count) {
    unsigned cap = (f->nv + count) * 2;
    AirValue *v = (AirValue *)realloc(f->v, cap * sizeof *v);
    if (!v) return 0;
    f->v = v;
    f->vcap = cap;
  }
  memmove(f->v + at + count, f->v + at, (f->nv - at) * sizeof *f->v);
  f->nv += count;
  memcpy(f->v + at, add, count * sizeof *add);
  f->block[block].end += count;
  for (unsigned k = block; k < f->nb; k++) {
    AirBlock *b = &f->block[k];
    if (k != block) { b->start += count; b->end += count; }
    if (air_exit_has_value(b->exit) &&
        b->result >= at) b->result += count;
  }
  for (unsigned i = at + count + 1; i < f->nv; i++) {
    AirValue *v = &f->v[i];
    int n = air_arity(v->op);
    if (n >= 1 && v->a >= at) v->a += count;
    if (n >= 2 && v->b >= at) v->b += count;
    if (n == 3 && v->c >= at) v->c += count;
    if (v->op == AIR_CALL) {
      const AirCall *c = &f->calls[v->aux];
      if (!c->is_short && v->a >= at) v->a += count;
    }
  }
  /* Update shared metadata once, even if a descriptor is referenced more
   * than once. Values before the insertion point retain their IDs. */
  for (unsigned i = 0; i < f->ncall_args; i++)
    if (f->call_args[i].val >= at) f->call_args[i].val += count;
  for (unsigned i = 0; i < f->ncalls; i++)
    if (f->calls[i].has_vargc_val && f->calls[i].vargc_val >= at)
      f->calls[i].vargc_val += count;
  return 1;
}

/* Insert the explicit template just before the old call and leave a typed
 * COPY in its former result slot. Existing emitters require no new opcode.
 * The caller must rerun AIR's local optimizer/liveness afterward. */
static inline int air_inline_splice_bounded(AirFunction *f, unsigned block,
                                            unsigned at, const AirInlineLeaf *leaf,
                                            unsigned caller_limit) {
  if (block >= f->nb || f->nv > caller_limit || caller_limit > 2048 ||
      (f->block_counts && f->block_counts[0] > 0 && f->block_counts[block] == 0) ||
      at < f->block[block].start || at >= f->block[block].end ||
      f->v[at].op != AIR_CALL || f->v[at].type == AIR_F32 ||
      (unsigned)f->v[at].aux >= f->ncalls || !leaf->n || leaf->n > AIR_INLINE_VALUES ||
      leaf->argc > AIR_INLINE_ARGS || leaf->result >= leaf->n ||
      (!f->skip_verify && !air_valid(f))) return 0;
  const AirCall *call = &f->calls[f->v[at].aux];
  int leaf_ret_f64 = leaf->value[leaf->result].type == AIR_F64;
  /* The template carries scalar values, not special ABI return homes,
   * by-value aggregates, recursive transfers or TLS resolver semantics. */
  if (!!call->ret_f64 != leaf_ret_f64 || call->is_vararg || call->has_vargc_val ||
      call->sysv_ret_abi || call->x64_tls_gd || call->x64_ms_abi || call->is_self_tail ||
      call->nargs != leaf->argc) return 0;
  unsigned args[AIR_INLINE_ARGS];
  for (unsigned j = 0; j < call->nargs; j++) {
    const AirCallArg *arg = &f->call_args[call->arg_start + j];
    AirType aty = f->v[arg->val].type;
    if (arg->on_stack.size || aty == AIR_F32 || !!arg->is_f64 != (aty == AIR_F64)) return 0;
    args[j] = arg->val;
  }

  AirValue add[AIR_INLINE_VALUES];
  unsigned ids[AIR_INLINE_VALUES], count = 0;
  for (unsigned i = 0; i < leaf->n; i++) {
    AirValue v = leaf->value[i];
    if (v.type == AIR_F32) return 0;
    if (v.op == AIR_ARG) {
      if (v.imm >= call->nargs ||
          !air_inline_types_fit(v.type, f->v[args[v.imm]].type)) return 0;
      ids[i] = args[v.imm];
      continue;
    }
    if (!air_inline_pure(&v) && !air_inline_reference_load(&v, leaf->value, i))
      return 0;
    int n = air_arity(v.op);
    if ((n >= 1 && v.a >= i) || (n >= 2 && v.b >= i) ||
        (n == 3 && v.c >= i)) return 0;
    if (n >= 1) v.a = ids[v.a];
    if (n >= 2) v.b = ids[v.b];
    if (n == 3) v.c = ids[v.c];
    v.line = f->v[at].line;
    ids[i] = at + count;
    add[count++] = v;
  }
  if (!air_inline_types_fit(leaf->value[leaf->result].type, f->v[at].type))
    return 0;
  if (!air_inline_insert_values(f,block,at,add,count)) return 0;
  AirValue *old = &f->v[at + count];
  *old = (AirValue){.op = AIR_COPY, .type = old->type,
                    .a = ids[leaf->result], .line = old->line};
  return 1;
}

static inline int air_inline_splice(AirFunction *f, unsigned block,
                                    unsigned at, const AirInlineLeaf *leaf) {
  unsigned limit = air_inline_pgo_budget(f, block, AIR_INLINE_CALLER_VALUES);
  if (!limit) return 0;
  return air_inline_splice_bounded(f, block, at, leaf, limit);
}

/* Recursion-guarded splice for multi-pass / transitive inliners: rejects
 * self-recursive calls (caller == callee) and expansion past max_depth. */
static inline int air_inline_splice_guarded(AirFunction *f, unsigned block,
                                            unsigned at, const AirInlineLeaf *leaf,
                                            unsigned caller_limit,
                                            const void *caller_id,
                                            const void *callee_id,
                                            unsigned depth, unsigned max_depth) {
  if ((caller_id && caller_id == callee_id) || depth >= max_depth)
    return 0;
  unsigned limit = air_inline_pgo_budget(f, block, caller_limit);
  if (!limit) return 0;
  return air_inline_splice_bounded(f, block, at, leaf, limit);
}
