/* Universal IR-level Tail-Call Optimization (TCO) for AIR.
 *
 * 1. Self-Tail-Recursion -> Loop (`air_optimize_tail_recursion` / `_ex`):
 *    Converts direct self-tail-calls into a preheader + loop backedge that
 *    updates parameter virtual variables (`AirVar`), giving guaranteed O(1)
 *    stack space on EVERY backend (x86-64 SysV/Win64, AArch64, RISC-V 64,
 *    s390x, E2K, WebAssembly) without ABI or callee-saved pitfalls.
 *
 * 2. Sibling / Mutual Tail-Call Marking (`air_mark_sibling_tail_calls`):
 *    Marks tail-position non-self calls (`AirCall.is_sibling_tail = 1`) when
 *    all frame/ABI safety preconditions hold, allowing native backends
 *    (x86-64, AArch64, RV64, s390x) to emit an epilogue + direct/indirect tail
 *    jump (`jmp` / `br` / `jalr x0` / `br r1`) when arguments fit in registers.
 */
#pragma once
#include "block_cfg.h"
#include "block_ir.h"
#include "air_aa.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
  unsigned self_tail_calls;
  unsigned sibling_tail_calls;
} AirTcoStats;

/* Return 1 if any AIR_FRAME_ADDR escapes its private load/store address role.
 *
 * Why: Reusing the current stack frame across recursive iterations (loop TCO)
 * or tearing down the frame before a sibling tail jump is unsound if a pointer
 * into the current frame was passed to a callee, stored into memory, saved in
 * a virtual variable, or otherwise escaped the frame's lifetime. */
static int air_tco_frame_escapes(const AirFunction *f) {
  if (f->ssa_mode) {
    /* Whole-function SSA frame-escape check over f->v[0..f->nv-1] and edge_args[]. */
    if (!f->nv) return 0;
    uint8_t *derived = (uint8_t *)calloc(f->nv, 1);
    if (!derived) return 1;
    int escapes = 0, changed = 1;
    unsigned pass = 0;
    while (changed && !escapes && pass++ < 8u) {
      changed = 0;
      for (unsigned k = 0; k < f->nb && !escapes; k++) {
        const AirBlock *b = &f->block[k];
        for (unsigned i = b->start; i < b->end && !escapes; i++) {
          const AirValue *v = &f->v[i];
          if (v->op == AIR_NOP) continue;
          if (v->op == AIR_FRAME_ADDR) {
            if (!derived[i]) { derived[i] = 1; changed = 1; }
            continue;
          }
          if (v->op == AIR_CALL) {
            const AirCall *c = &f->calls[v->aux];
            if (!c->is_short && v->a < f->nv && derived[v->a]) { escapes = 1; break; }
            if (c->has_vargc_val && c->vargc_val < f->nv && derived[c->vargc_val]) { escapes = 1; break; }
            for (unsigned j = 0; j < c->nargs; j++) {
              unsigned av = f->call_args[c->arg_start + j].val;
              if (av < f->nv && derived[av]) { escapes = 1; break; }
            }
            continue;
          }
          int arity = air_mode_arity(v->op, v->aux);
          int da = (arity >= 1 && v->a < f->nv && derived[v->a]);
          int db = (arity >= 2 && v->b < f->nv && derived[v->b]);
          int dc = (arity == 3 && v->c < f->nv && derived[v->c]);
          if (!da && !db && !dc) continue;
          AirAaUse use = air_aa_derive_use(v, da, db, dc);
          if (use == AIR_AA_USE_ESCAPE) escapes = 1;
          else if (use == AIR_AA_USE_DERIVED && !derived[i]) { derived[i] = 1; changed = 1; }
        }
        if (!escapes && air_exit_has_value(b->exit) && b->result < f->nv && derived[b->result])
          escapes = 1;
        /* Propagate derived bits across SSA edge tuples into destination PHIs. */
        uint32_t ef = air_block_edge_first(b);
        if (!escapes && ef != UINT32_MAX && f->edge_arg_off && f->edge_args) {
          unsigned ned = 0;
          if (b->exit == AIR_JMP || b->exit == AIR_NEXT) ned = 1;
          else if (b->exit == AIR_JNZ) ned = 2;
          else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches)
            ned = 1u + f->switches[b->target].count;
          for (unsigned j = 0; j < ned && ef + j < f->nedges; j++) {
            unsigned dst = (b->exit == AIR_NEXT) ? (k + 1u) :
                           (b->exit == AIR_JMP) ? b->target :
                           (b->exit == AIR_JNZ) ? (j == 0 ? air_jnz_false(b, k) : b->target) :
                           (j == 0 ? f->switches[b->target].default_block
                                   : f->switch_cases[f->switches[b->target].start + j - 1u].block);
            if (dst >= f->nb) continue;
            uint32_t dps = air_block_param_start(&f->block[dst]);
            uint32_t a0 = f->edge_arg_off[ef + j], a1 = f->edge_arg_off[ef + j + 1u];
            for (uint32_t p = 0; p < a1 - a0; p++) {
              uint32_t av = f->edge_args[a0 + p];
              if (av < f->nv && derived[av] && dps + p < f->nv && !derived[dps + p]) {
                derived[dps + p] = 1;
                changed = 1;
              }
            }
          }
        }
      }
    }
    free(derived);
    return escapes;
  }
  unsigned max_blk = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    unsigned len = f->block[k].end - f->block[k].start;
    if (len > max_blk) max_blk = len;
  }
  if (!max_blk) return 0;
  uint8_t *derived = (uint8_t *)malloc(max_blk);
  if (!derived) return 1; /* Fail closed on OOM. */

  int escapes = 0;
  for (unsigned k = 0; k < f->nb && !escapes; k++) {
    const AirBlock *b = &f->block[k];
    unsigned start = b->start, len = b->end - start;
    if (!len) continue;
    memset(derived, 0, len);

    for (unsigned i = start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      unsigned rel = i - start;
      if (v->op == AIR_FRAME_ADDR) {
        derived[rel] = 1;
        continue;
      }
      int arity = air_mode_arity(v->op, v->aux);
      /* A variable read can name a value defined in another block (short
       * circuit merges, conditional expressions).  The per-block `derived`
       * map cannot prove anything about those, so fail closed: keeping the
       * frame alive is always safe, and this only disables TCO. */
      if ((arity >= 1 && (v->a < start || v->a >= b->end)) ||
          (arity >= 2 && (v->b < start || v->b >= b->end)) ||
          (arity == 3 && (v->c < start || v->c >= b->end))) {
        escapes = 1;
        break;
      }
      int da = (arity >= 1 && derived[v->a - start]);
      int db = (arity >= 2 && derived[v->b - start]);
      int dc = (arity == 3 && derived[v->c - start]);

      if (v->op == AIR_CALL) {
        const AirCall *c = &f->calls[v->aux];
        if (!c->is_short && derived[v->a - start]) { escapes = 1; break; }
        if (c->has_vargc_val && derived[c->vargc_val - start]) { escapes = 1; break; }
        for (unsigned j = 0; j < c->nargs; j++) {
          if (derived[f->call_args[c->arg_start + j].val - start]) {
            escapes = 1;
            break;
          }
        }
        if (escapes) break;
        continue;
      }
      if (!da && !db && !dc) continue;

      AirAaUse use = air_aa_derive_use(v, da, db, dc);
      if (use == AIR_AA_USE_ESCAPE) escapes = 1;
      else if (use == AIR_AA_USE_DERIVED) derived[rel] = 1;
    }
    if (!escapes && air_exit_has_value(b->exit) && derived[b->result - start])
      escapes = 1;
  }
  free(derived);
  return escapes;
}

/* Function-wide safety preconditions shared by self-tail-recursion and sibling TCO. */
static int air_tco_function_eligible(const AirFunction *f) {
  if(f->param_stack||f->sysv_ret_abi)return 0;
  for(unsigned j=0;j<f->ncall_args;j++)if(f->call_args[j].on_stack.size)return 0;
  for(unsigned j=0;j<f->ncalls;j++)if(f->calls[j].sysv_ret_abi)return 0;
  if (!f || !f->nb || !f->block || (!f->nv && f->nb == 0)) return 0;
  /* Variadic functions unpack caller-supplied argument save areas that cannot
   * be reconstructed on a loop backedge or transferred via a tail jump. */
  if (f->is_vararg) return 0;
  /* Inline assembly blobs may observe stack layout, return addresses, or
   * implicit register/memory state that TCO cannot prove invariant. */
  if (f->nasms) return 0;
  /* Pinned physical registers carry explicit prologue/epilogue save-restore
   * contracts and fixed register bindings across the function body. */
  if (f->npins) return 0;
  /* Functions that capture their stack frame via setjmp/getcontext must keep
   * that frame intact until longjmp returns; popping or reusing the frame via
   * self or sibling TCO lets the tail callee overwrite the saved frame. */
  if (f->has_setjmp) return 0;
  /* Exception / setjmp frames register frame-scoped unwind records; looping
   * or tail-jumping without unwinding would leave stale handler state. */
  for (unsigned i = 0; i < f->nv; i++) {
    if (f->v[i].op == AIR_WASM_TRY || f->v[i].op == AIR_WASM_LONGJMP)
      return 0;
  }
  /* Escaping frame addresses require distinct per-activation stack storage. */
  if (air_tco_frame_escapes(f)) return 0;
  return 1;
}

/* True if block `tgt` has no side effects and immediately returns constant 0
 * (following empty forwarding blocks from structured `if (...) call(); }`). */
static int air_tco_is_trivial_void_ret(const AirFunction *f, unsigned tgt) {
  for (unsigned hops = 0; hops < 8 && tgt < f->nb; hops++) {
    const AirBlock *b = &f->block[tgt];
    int empty = 1;
    for (unsigned i = b->start; i < b->end; i++) {
      if (f->v[i].op != AIR_NOP) { empty = 0; break; }
    }
    if (empty && (b->exit == AIR_NEXT || b->exit == AIR_JMP)) {
      unsigned next = (b->exit == AIR_NEXT) ? (tgt + 1) : b->target;
      if (next == tgt) return 0;
      tgt = next;
      continue;
    }
    if (b->exit != AIR_RET) return 0;
    for (unsigned i = b->start; i < b->end; i++) {
      AirOp op = f->v[i].op;
      if (op != AIR_NOP && op != AIR_IMM && op != AIR_COPY)
        return 0;
    }
    unsigned r = b->result;
    while (f->v[r].op == AIR_COPY) r = f->v[r].a;
    return f->v[r].op == AIR_IMM && f->v[r].imm == 0;
  }
  return 0;
}

/* True if block `k` ends in a tail call at `*out_call_id` with no intervening
 * side effects between the call and the return. */
static int air_tco_find_tail_call(const AirFunction *f, unsigned k,
                                  int is_void_ret, unsigned *out_call_id) {
  const AirBlock *b = &f->block[k];
  if (b->end <= b->start) return 0;

  if (b->exit == AIR_RET) {
    unsigned r = b->result;
    while (f->v[r].op == AIR_COPY &&
           (f->v[r].type == f->v[f->v[r].a].type ||
            (air_int_width(f->v[r].type) == 64 && air_int_width(f->v[f->v[r].a].type) == 64)))
      r = f->v[r].a;
    if (f->v[r].op == AIR_CALL) {
      for (unsigned i = r + 1; i < b->end; i++) {
        AirOp op = f->v[i].op;
        if (op == AIR_CALL || op == AIR_RAW_ASM || air_mode_has_side_effect(op, f->v[i].aux))
          return 0;
      }
      *out_call_id = r;
      return 1;
    }
    if (is_void_ret && f->v[r].op == AIR_IMM && f->v[r].imm == 0) {
      for (unsigned i = b->end; i > b->start; i--) {
        unsigned idx = i - 1;
        AirOp op = f->v[idx].op;
        if (op == AIR_CALL) {
          *out_call_id = idx;
          return 1;
        }
        if (op == AIR_RAW_ASM || air_mode_has_side_effect(op, f->v[idx].aux))
          return 0;
      }
    }
    return 0;
  }

  if (is_void_ret && (b->exit == AIR_NEXT || b->exit == AIR_JMP)) {
    unsigned tgt = (b->exit == AIR_NEXT) ? (k + 1) : b->target;
    if (!air_tco_is_trivial_void_ret(f, tgt)) return 0;
    for (unsigned i = b->end; i > b->start; i--) {
      unsigned idx = i - 1;
      AirOp op = f->v[idx].op;
      if (op == AIR_CALL) {
        *out_call_id = idx;
        return 1;
      }
      if (op == AIR_RAW_ASM || air_mode_has_side_effect(op, f->v[idx].aux))
        return 0;
    }
  }
  return 0;
}

static int air_tco_call_matches_self(const AirFunction *f, unsigned call_id,
                                     uint64_t self_addr) {
  const AirValue *v = &f->v[call_id];
  const AirCall *c = &f->calls[v->aux];
  int is_self = c->is_self_tail != 0;
  if (!is_self && self_addr != 0 && !c->is_short &&
      f->v[v->a].op == AIR_IMM && f->v[v->a].imm == self_addr) {
    is_self = 1;
  }
  if (!is_self) return 0;
  if (c->is_vararg || c->nargs != f->argc) return 0;
  if (c->ret_f64 != (uint8_t)(f->ret_f64 != 0)) return 0;
  for (unsigned j = 0; j < f->argc; j++) {
    if((f->param_f64&&air_x64_vec_arg_bytes(f->param_f64[j]))||
       air_x64_vec_arg_bytes(f->call_args[c->arg_start+j].is_f64))return 0;
    uint8_t pf = f->param_f64 ? (uint8_t)(f->param_f64[j] != 0) : 0;
    if ((uint8_t)(f->call_args[c->arg_start + j].is_f64 != 0) != pf)
      return 0;
  }
  return 1;
}

/* Convert all qualifying self-tail-calls in `f` into a loop backedge to the
 * original entry block, updating dedicated parameter virtual variables.
 *
 * Returns the number of self-tail-call sites transformed (0 if none or
 * ineligible). On transformation, `f->v`, `f->block`, and `f->vars` are
 * replaced with heap-owned arrays (freeing previous arrays when their `*cap`
 * indicates heap ownership). */
static unsigned air_optimize_tail_recursion_ex(AirFunction *f,
                                               uint64_t self_addr,
                                               int is_void_ret) {
  if (!air_tco_function_eligible(f)) return 0;
  if (!f->ncalls || f->nb + 1 > AIR_MAX_BLOCKS) return 0;
  (void)air_cfg_thread_calls(f);

  uint8_t *is_tco = (uint8_t *)calloc(f->nb, 1);
  unsigned *tail_id = (unsigned *)calloc(f->nb, sizeof *tail_id);
  if (!is_tco || !tail_id) {
    free(is_tco);
    free(tail_id);
    return 0;
  }

  unsigned ntco = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    unsigned cid = 0;
    if (air_tco_find_tail_call(f, k, is_void_ret, &cid) &&
        air_tco_call_matches_self(f, cid, self_addr)) {
      is_tco[k] = 1;
      tail_id[k] = cid;
      ntco++;
    }
  }
  if (!ntco) {
    free(is_tco);
    free(tail_id);
    return 0;
  }

  /* Infer exact parameter AirType from actual AIR_ARG values (and tail-call
   * argument values for unread parameters) so AIR_F32 and exact integer types
   * are preserved instead of collapsing !param_f64[j] to AIR_I64 or F32 to F64. */
  AirType *param_types = f->argc ? (AirType *)malloc(f->argc * sizeof *param_types) : NULL;
  uint8_t *param_seen = f->argc ? (uint8_t *)calloc(f->argc, 1) : NULL;
  if (f->argc && (!param_types || !param_seen)) {
    free(param_types);
    free(param_seen);
    free(is_tco);
    free(tail_id);
    return 0;
  }
  for (unsigned j = 0; j < f->argc; j++)
    param_types[j] = (f->param_f64 && f->param_f64[j]) ? AIR_F64 : AIR_I64;

  int type_conflict = 0;
  for (unsigned i = 0; i < f->nv && !type_conflict; i++) {
    const AirValue *v = &f->v[i];
    if (v->op != AIR_ARG || v->imm >= f->argc) continue;
    unsigned j = (unsigned)v->imm;
    if (!param_seen[j]) {
      param_types[j] = v->type;
      param_seen[j] = 1;
    } else if (param_types[j] != v->type) {
      if (param_types[j] == AIR_F32 || v->type == AIR_F32 ||
          air_is_float_type(param_types[j]) != air_is_float_type(v->type) ||
          air_int_width(param_types[j]) != air_int_width(v->type)) {
        type_conflict = 1;
      }
    }
  }
  for (unsigned k = 0; k < f->nb && !type_conflict; k++) {
    if (!is_tco[k]) continue;
    const AirCall *c = &f->calls[f->v[tail_id[k]].aux];
    for (unsigned j = 0; j < f->argc; j++) {
      AirType at = f->v[f->call_args[c->arg_start + j].val].type;
      if (!param_seen[j]) {
        param_types[j] = at;
        param_seen[j] = 1;
      } else if (param_types[j] != at &&
                 (param_types[j] == AIR_F32 || at == AIR_F32 ||
                  air_is_float_type(param_types[j]) != air_is_float_type(at) ||
                  air_int_width(param_types[j]) != air_int_width(at))) {
        type_conflict = 1;
        break;
      }
    }
  }
  if (type_conflict) {
    free(param_types);
    free(param_seen);
    free(is_tco);
    free(tail_id);
    return 0;
  }

  /* Compute exact output value count and check IR limits before mutating `f`. */
  size_t new_nv_sz = (size_t)f->argc * 2u;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (is_tco[k])
      new_nv_sz += (size_t)(tail_id[k] - b->start) + (size_t)f->argc;
    else
      new_nv_sz += (size_t)(b->end - b->start);
  }
  if (new_nv_sz > AIR_MAX_VALUES) {
    free(param_types);
    free(param_seen);
    free(is_tco);
    free(tail_id);
    return 0;
  }
  unsigned new_nv = (unsigned)new_nv_sz;
  unsigned new_nb = f->nb + 1;

  AirValue *new_v = (AirValue *)calloc(new_nv ? new_nv : 1u, sizeof *new_v);
  AirBlock *new_block = (AirBlock *)calloc(new_nb, sizeof *new_block);
  unsigned param_base = f->nvars;
  unsigned new_nvars = f->nvars + f->argc;
  AirVar *new_vars = f->vars;
  int alloc_vars = 0;
  if (f->argc > 0 && new_nvars > f->varcap) {
    new_vars = (AirVar *)calloc(new_nvars, sizeof *new_vars);
    alloc_vars = 1;
  }
  if (!new_v || !new_block || (alloc_vars && !new_vars)) {
    free(new_v);
    free(new_block);
    if (alloc_vars) free(new_vars);
    free(param_types);
    free(param_seen);
    free(is_tco);
    free(tail_id);
    return 0;
  }

  if (alloc_vars) {
    if (f->vars && f->nvars)
      memcpy(new_vars, f->vars, f->nvars * sizeof *new_vars);
    if (f->varcap > 0)
      free(f->vars);
    f->vars = new_vars;
    f->varcap = new_nvars;
  }
  for (unsigned j = 0; j < f->argc; j++) {
    AirType pt = param_types[j];
    f->vars[param_base + j] = (AirVar){ .type = pt, .uses = 2u + ntco };
  }
  f->nvars = new_nvars;

  /* Block 0 (preheader): materialize incoming ABI args into parameter AirVars. */
  unsigned cur = 0;
  int entry_line = air_block_line(f, 0);
  for (unsigned j = 0; j < f->argc; j++) {
    AirType pt = param_types[j];
    unsigned arg_val = cur;
    new_v[cur++] = (AirValue){ .op = AIR_ARG, .type = pt, .imm = j, .line = entry_line };
    new_v[cur++] = (AirValue){ .op = AIR_VSET, .type = pt, .a = arg_val,
                               .imm = param_base + j, .line = entry_line };
  }
  new_block[0] = (AirBlock){
    .start = 0, .end = cur, .result = 0, .target = 0,
    .exit = AIR_NEXT
  };

  /* Old blocks 0..nb-1 shift to 1..nb; old block 0 becomes the loop header (1). */
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    unsigned old_start = b->start;
    unsigned new_start = cur;
    unsigned copy_end = is_tco[k] ? tail_id[k] : b->end;

    for (unsigned i = old_start; i < copy_end; i++) {
      AirValue v = f->v[i];
      int arity = air_mode_arity(v.op, v.aux);
      if (arity >= 1) v.a = v.a - old_start + new_start;
      if (arity >= 2) v.b = v.b - old_start + new_start;
      if (arity == 3) v.c = v.c - old_start + new_start;
      if (v.op == AIR_ARG) {
        v.op = AIR_VGET;
        v.imm = param_base + v.imm;
      } else if (v.op == AIR_LADDR) {
        v.aux += 1;
      } else if (v.op == AIR_CALL) {
        AirCall *c = &f->calls[v.aux];
        if (!c->is_short) v.a = v.a - old_start + new_start;
        if (c->has_vargc_val) c->vargc_val = c->vargc_val - old_start + new_start;
        for (unsigned j = 0; j < c->nargs; j++) {
          f->call_args[c->arg_start + j].val =
            f->call_args[c->arg_start + j].val - old_start + new_start;
        }
      }
      new_v[cur++] = v;
    }

    if (is_tco[k]) {
      const AirValue *cv = &f->v[tail_id[k]];
      const AirCall *c = &f->calls[cv->aux];
      /* All call arguments were already computed into block-local SSA values
       * before `tail_id[k]`, so sequential VSETs are equivalent to a parallel
       * parameter assignment with zero aliasing hazards. */
      for (unsigned j = 0; j < f->argc; j++) {
        unsigned arg_val = f->call_args[c->arg_start + j].val - old_start + new_start;
        AirType pt = param_types[j];
        new_v[cur++] = (AirValue){
          .op = AIR_VSET, .type = pt, .a = arg_val,
          .imm = param_base + j, .line = cv->line
        };
      }
      new_block[k + 1] = (AirBlock){
        .start = new_start, .end = cur, .result = 0, .target = 1,
        .exit = AIR_JMP
      };
    } else {
      AirBlock nb_out = *b;
      nb_out.start = new_start;
      nb_out.end = cur;
      if (air_exit_has_value(nb_out.exit))
        nb_out.result = b->result - old_start + new_start;
      if (nb_out.exit == AIR_JMP || nb_out.exit == AIR_JNZ)
        nb_out.target = b->target + 1;
      if (nb_out.exit == AIR_JNZ && (b->flags & AIR_BLOCK_EXPLICIT_FALSE))
        air_block_set_jnz_false(&nb_out, b->target_false + 1);
      new_block[k + 1] = nb_out;
    }
  }

  for (unsigned s = 0; s < f->nswitches; s++)
    f->switches[s].default_block += 1;
  for (unsigned sc = 0; sc < f->nswitch_cases; sc++)
    f->switch_cases[sc].block += 1;

  if (f->vcap > 0) free(f->v);
  if (f->bcap > 0) free(f->block);
  f->v = new_v;
  f->nv = cur;
  f->vcap = cur;
  f->block = new_block;
  f->nb = new_nb;
  f->bcap = new_nb;
  /* If all calls were eliminated by self-TCO, clear ncalls/ncall_args so
   * backends that check f->ncalls (e.g. standalone WASM or leaf frame
   * elision) see a pure call-free loop. */
  int any_call = 0;
  for (unsigned i = 0; i < cur; i++) {
    if (new_v[i].op == AIR_CALL) { any_call = 1; break; }
  }
  if (!any_call) {
    f->ncalls = 0;
    f->ncall_args = 0;
  }
  /* Block count changed; drop optional borrowed PGO arrays so indices stay valid. */
  f->block_counts = NULL;
  f->branch_prob = NULL;

  free(param_types);
  free(param_seen);
  free(is_tco);
  free(tail_id);
  return ntco;
}

static inline unsigned air_optimize_tail_recursion(AirFunction *f, uint64_t self_addr) {
  return air_optimize_tail_recursion_ex(f, self_addr, 0);
}

/* Mark non-self tail-position calls for native sibling tail-call emission
 * (`jmp` / `br` / `jalr x0` / `br r1`). Each native backend additionally
 * checks its own register-only argument budget before emitting a tail jump,
 * falling back to a normal call + return if stack arguments are required. */
static unsigned air_mark_sibling_tail_calls_mode(AirFunction *f, int thread) {
  if (air_function_feature_enabled(f, AIR_OPT_FEATURE_NO_SIBLING_TCO)) return 0;
  if (!air_tco_function_eligible(f) || f->bc_fail_fn || !f->ncalls) return 0;
  if (thread) (void)air_cfg_thread_calls(f);

  unsigned marked = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    AirBlock *b = &f->block[k];
    if (b->exit != AIR_RET) continue;
    unsigned cid = 0;
    if (!air_tco_find_tail_call(f, k, 0, &cid)) continue;

    /* Ensure `b->result` is directly `cid` (or a COPY chain from `cid`). */
    unsigned r = b->result;
    while (f->v[r].op == AIR_COPY) r = f->v[r].a;
    if (r != cid) continue;

    AirCall *c = &f->calls[f->v[cid].aux];
    if (c->x64_tls_gd || c->is_vararg || c->ret_f64 != (uint8_t)(f->ret_f64 != 0)) continue;

    /* Collapse any trailing pure values/copies after `cid` into NOPs so native
     * backends see `cid` as the final live instruction before `AIR_RET`. */
    for (unsigned i = cid + 1; i < b->end; i++)
      f->v[i].op = AIR_NOP;
    b->result = cid;
    c->is_sibling_tail = 1;
    marked++;
  }
  return marked;
}
static unsigned air_mark_sibling_tail_calls(AirFunction *f) {
  return air_mark_sibling_tail_calls_mode(f, 1);
}
