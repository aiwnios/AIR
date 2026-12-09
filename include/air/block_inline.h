/* Bounded integer leaf inlining. No symbol resolution or code-address cache:
 * the caller must establish that a template is for this exact live callee. */
#pragma once
#include "block_ir.h"

enum { AIR_INLINE_VALUES = 8, AIR_INLINE_SOURCE_VALUES = 32,
       AIR_INLINE_ARGS = 4, AIR_INLINE_CALLER_VALUES = 512 };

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
    return 1;
  case AIR_ICMP:
    return (unsigned)v->aux <= AIR_CC_UGE;
  case AIR_SEXT: case AIR_ZEXT:
    return v->aux == 1 || v->aux == 2 || v->aux == 4;
  default:
    return 0;
  }
}

/* Prove an entire leaf body pure. AIR parameters often start with local
 * frame stores; allow only one full-width store of an incoming integer
 * argument to each distinct, aligned frame slot and loads of those slots.
 * A frame address cannot be an operand or return value of the template. */
static inline int air_inline_extract(const AirFunction *f, AirInlineLeaf *out) {
  if (!f->nb || f->nb > 4 || f->nv > AIR_INLINE_SOURCE_VALUES ||
      f->argc > AIR_INLINE_ARGS || f->ret_f64 || f->is_vararg ||
      f->ncalls || f->npins || f->nasms || f->extra_frame || f->bc_fail_fn ||
      f->block[0].exit != AIR_RET || !air_valid(f))
    return 0;
  /* The frontend emits a leave-label block after an explicit return.
   * It and any following blocks are unreachable from the function entry;
   * reject label-address exposure rather than assume an alternate entry. */
  for (unsigned i = 0; i < f->nv; i++)
    if (f->v[i].op == AIR_LADDR) return 0;
  AirInlineLeaf leaf = {.argc = f->argc};
  unsigned ids[AIR_INLINE_SOURCE_VALUES];
  struct { int64_t off; unsigned value; } homes[AIR_INLINE_ARGS];
  unsigned nhome = 0;
  for (unsigned i = 0; i < f->block[0].end; i++) {
    AirValue v = f->v[i];
    ids[i] = UINT32_MAX;
    if (v.op == AIR_NOP || v.op == AIR_FRAME_ADDR) continue;
    if (v.type == AIR_F64) return 0;
    if (v.op == AIR_STORE || v.op == AIR_LOAD) {
      const AirValue *addr = &f->v[v.a];
      int64_t off = (int64_t)addr->imm;
      int local = off >= -(int64_t)f->frame_size && off <= -8;
      int home = off >= 16 && off <= f->neg_span;
      if (addr->op != AIR_FRAME_ADDR || (v.aux & ~16) != 8 || (off & 7) ||
          !(local || home)) return 0;
      unsigned j = 0;
      while (j < nhome && homes[j].off != off) j++;
      if (v.op == AIR_LOAD) {
        if (j == nhome || leaf.value[homes[j].value].type != v.type) return 0;
        ids[i] = homes[j].value;
      } else {
        unsigned src = ids[v.b];
        if (j != nhome || nhome == AIR_INLINE_ARGS || src == UINT32_MAX ||
            leaf.value[src].op != AIR_ARG) return 0;
        homes[nhome].off = off;
        homes[nhome++].value = src;
      }
      continue;
    }
    if (v.op != AIR_ARG && !air_inline_pure(&v)) return 0;
    if (leaf.n == AIR_INLINE_VALUES) return 0;
    int n = air_arity(v.op);
    if (n >= 1 && (v.a = ids[v.a]) == UINT32_MAX) return 0;
    if (n >= 2 && (v.b = ids[v.b]) == UINT32_MAX) return 0;
    if (n == 3 && (v.c = ids[v.c]) == UINT32_MAX) return 0;
    leaf.value[leaf.n] = v;
    ids[i] = leaf.n++;
  }
  leaf.result = ids[f->block[0].result];
  if (leaf.result == UINT32_MAX) return 0;
  *out = leaf;
  return 1;
}

/* Insert the explicit template just before the old call and leave a typed
 * COPY in its former result slot. Existing emitters require no new opcode.
 * The caller must rerun AIR's local optimizer/liveness afterward. */
static inline int air_inline_splice(AirFunction *f, unsigned block,
                                    unsigned at, const AirInlineLeaf *leaf) {
  if (block >= f->nb || f->nv > AIR_INLINE_CALLER_VALUES ||
      at < f->block[block].start || at >= f->block[block].end ||
      f->v[at].op != AIR_CALL || f->v[at].type == AIR_F64 ||
      (unsigned)f->v[at].aux >= f->ncalls || leaf->n > AIR_INLINE_VALUES ||
      leaf->argc > AIR_INLINE_ARGS || leaf->result >= leaf->n ||
      !air_valid(f)) return 0;
  const AirCall *call = &f->calls[f->v[at].aux];
  if (call->ret_f64 || call->is_vararg || call->has_vargc_val ||
      call->nargs != leaf->argc) return 0;
  unsigned args[AIR_INLINE_ARGS];
  for (unsigned j = 0; j < call->nargs; j++) {
    const AirCallArg *arg = &f->call_args[call->arg_start + j];
    if (arg->is_f64 || f->v[arg->val].type == AIR_F64) return 0;
    args[j] = arg->val;
  }

  AirValue add[AIR_INLINE_VALUES];
  unsigned ids[AIR_INLINE_VALUES], count = 0;
  for (unsigned i = 0; i < leaf->n; i++) {
    AirValue v = leaf->value[i];
    if (v.type == AIR_F64) return 0;
    if (v.op == AIR_ARG) {
      if (v.imm >= call->nargs) return 0;
      ids[i] = args[v.imm];
      continue;
    }
    if (!air_inline_pure(&v)) return 0;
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
  if (count) {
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
      if ((b->exit == AIR_RET || b->exit == AIR_JNZ || b->exit == AIR_JMPI) &&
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
  }
  AirValue *old = &f->v[at + count];
  *old = (AirValue){.op = AIR_COPY, .type = old->type,
                    .a = ids[leaf->result], .line = old->line};
  return 1;
}
