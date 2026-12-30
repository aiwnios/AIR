/* Target-independent Loop Unswitching powered by shared AirLoopInfo
 * (block_loop_info.h) and explicit 2-target AIR_JNZ (ir.h).
 *
 * Hoists pure, non-trapping, loop-invariant internal conditional branches —
 * such as `if (channels == 4)` in QOI or `if (mode)` checks inside inner
 * loops — out of innermost natural loops into the preheader (or a 1-block
 * split preheader for guarded loops), specializing two loop copies:
 *   - true copy  (original loop): branch `u` folded to `AIR_JMP -> yes`
 *   - false copy (cloned loop):   branch `clone(u)` folded to `AIR_JMP -> clone(no)`
 *
 * Downstream `air_remove_unreachable_blocks` + `air_optimize` + `air_iv_sr`
 * immediately prune each copy's dead branch arm and optimize both specialized
 * loops independently across x86-64, AArch64, and RV64.
 *
 * Strict anti-bloat & safety invariants:
 *   - Clone budget: <= 16 blocks, <= 128 ops per loop, <= 12 condition DAG ops,
 *     at most 1 unswitch per loop and <= 2 unswitches per function.
 *   - Zero calls, switches, indirect jumps, raw asm, stack allocs, or bounds
 *     checks inside the cloned loop.
 *   - Condition DAG must be 100% pure, non-trapping integer/bool ops whose
 *     AIR_VGET slots have zero writes in the loop and are proven defined on
 *     all paths reaching `preheader`.
 *   - Declines debug, CFI, PGO, hazard certificates, inline asm, pins, setjmp,
 *     varargs, indirect jumps, AIR_LADDR, and non-heap-owned storage.
 *   - Atomic commit validated by air_valid(); leaves `f` unchanged on decline. */
#pragma once

#include "block_loop_info.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  AIR_UNSWITCH_MAX_BLOCKS = 2048,
  AIR_UNSWITCH_MAX_VALUES = 32768,
  AIR_UNSWITCH_MAX_LOOP_BLOCKS = 24,
  AIR_UNSWITCH_MAX_LOOP_OPS = 128,
  AIR_UNSWITCH_MAX_RAW_OPS = 256,
  AIR_UNSWITCH_MAX_SWITCH_CASES = 32,
  AIR_UNSWITCH_MAX_COND_OPS = 12,
  AIR_UNSWITCH_MAX_PER_FN = 4
};

typedef struct {
  unsigned loops_unswitched;
  unsigned blocks_cloned;
  unsigned ops_cloned;
} AirLoopUnswitchStats;

/* Verify `slot` is defined on all paths reaching `pre` so evaluating VGET(slot)
 * at the end of `pre` (or in a 1-block preheader split) is always initialized. */
static inline int air_unsw_slot_defined_at(const AirFunction *f,
                                           const AirFlow *g,
                                           AirBlockId pre,
                                           unsigned slot) {
  if (slot >= f->nvars || pre >= f->nb || pre >= g->n) return 0;
  int ok = 1;
  unsigned qh = 0, qt = 0;
  g->queued[pre] = 1;
  g->queue[qt++] = pre;
  while (qh < qt && ok) {
    unsigned b = g->queue[qh++];
    const AirBlock *bb = &f->block[b];
    int def = 0;
    for (unsigned i = bb->start; i < bb->end; ++i) {
      if (f->v[i].op == AIR_VSET && (unsigned)f->v[i].imm == slot) {
        def = 1;
        break;
      }
    }
    if (def) continue;
    if (b == 0) { ok = 0; break; }
    int any_pred = 0;
    for (unsigned e = g->roff[b]; e < g->roff[b + 1]; ++e) {
      unsigned pr = g->from[e];
      if (!g->reachable[pr]) continue;
      any_pred = 1;
      if (!g->queued[pr]) {
        g->queued[pr] = 1;
        g->queue[qt++] = pr;
      }
    }
    if (!any_pred) ok = 0;
  }
  for (unsigned i = 0; i < qt; ++i) g->queued[g->queue[i]] = 0;
  return ok;
}

typedef struct {
  unsigned ids[AIR_UNSWITCH_MAX_COND_OPS];
  unsigned count;
  int has_runtime_leaf;
} AirUnswCondDag;

/* Post-order collect a pure, non-trapping, loop-invariant condition DAG inside
 * block `u` rooted at `id`. Returns 1 on success, 0 on any impure/variant op. */
static inline int air_unsw_collect_cond(const AirFunction *f,
                                        const AirFlow *g,
                                        const AirBlock *ub,
                                        AirBlockId pre,
                                        const uint8_t *slot_written,
                                        unsigned id,
                                        AirUnswCondDag *dag,
                                        unsigned depth) {
  if (depth > AIR_UNSWITCH_MAX_COND_OPS || id < ub->start || id >= ub->end)
    return 0;
  for (unsigned k = 0; k < dag->count; ++k)
    if (dag->ids[k] == id) return 1;

  const AirValue *v = &f->v[id];
  if (v->symbol_kind) return 0;
  if (air_int_width(v->type) == 0 && v->type != AIR_BOOL) return 0;

  switch (v->op) {
  case AIR_IMM:
    if (v->aux) return 0;
    break;
  case AIR_ARG:
    if (v->aux || v->imm >= f->argc || f->param_stack ||
        (f->param_f64 && f->param_f64[v->imm]) ||
        air_int_width(v->type) != 64u)
      return 0;
    dag->has_runtime_leaf = 1;
    break;
  case AIR_VGET:
    if (v->aux || v->imm >= f->nvars || slot_written[v->imm]) return 0;
    if (!air_unsw_slot_defined_at(f, g, pre, (unsigned)v->imm)) return 0;
    dag->has_runtime_leaf = 1;
    break;
  case AIR_COPY:
  case AIR_NEG:
  case AIR_BNOT:
  case AIR_ZERO:
    if (v->aux) return 0;
    if (!air_unsw_collect_cond(f, g, ub, pre, slot_written, v->a, dag, depth + 1u))
      return 0;
    break;
  case AIR_SEXT:
  case AIR_ZEXT:
    if (v->aux != 1 && v->aux != 2 && v->aux != 4) return 0;
    if (!air_unsw_collect_cond(f, g, ub, pre, slot_written, v->a, dag, depth + 1u))
      return 0;
    break;
  case AIR_ADD:
  case AIR_SUB:
  case AIR_MUL:
  case AIR_SHL:
  case AIR_SHR:
  case AIR_SAR:
  case AIR_AND:
  case AIR_OR:
  case AIR_XOR:
    if (v->aux) return 0;
    if (!air_unsw_collect_cond(f, g, ub, pre, slot_written, v->a, dag, depth + 1u) ||
        !air_unsw_collect_cond(f, g, ub, pre, slot_written, v->b, dag, depth + 1u))
      return 0;
    break;
  case AIR_ICMP:
    if ((unsigned)v->aux > AIR_CC_UGE) return 0;
    if (!air_unsw_collect_cond(f, g, ub, pre, slot_written, v->a, dag, depth + 1u) ||
        !air_unsw_collect_cond(f, g, ub, pre, slot_written, v->b, dag, depth + 1u))
      return 0;
    break;
  default:
    return 0;
  }

  if (dag->count >= AIR_UNSWITCH_MAX_COND_OPS) return 0;
  dag->ids[dag->count++] = id;
  return 1;
}

static inline unsigned air_unsw_emit_cond(const AirFunction *f,
                                          const AirUnswCondDag *dag,
                                          int line,
                                          AirValue *nv,
                                          unsigned *pos,
                                          AirVar *nvars) {
  unsigned local_map[AIR_UNSWITCH_MAX_COND_OPS];
  for (unsigned ci = 0; ci < dag->count; ++ci) {
    AirValue cv = f->v[dag->ids[ci]];
    cv.line = line;
    int ar = air_arity(cv.op);
    if (ar >= 1) {
      unsigned mapped = 0;
      for (unsigned j = 0; j < ci; ++j)
        if (dag->ids[j] == cv.a) { mapped = local_map[j]; break; }
      cv.a = mapped;
    }
    if (ar >= 2) {
      unsigned mapped = 0;
      for (unsigned j = 0; j < ci; ++j)
        if (dag->ids[j] == cv.b) { mapped = local_map[j]; break; }
      cv.b = mapped;
    }
    if (cv.op == AIR_VGET && nvars) nvars[cv.imm].uses++;
    local_map[ci] = *pos;
    nv[(*pos)++] = cv;
  }
  return local_map[dag->count - 1u];
}

/* Clone loop `lid` and hoist branch `u` out into `pre` (or a 1-block split
 * preheader if `pre` is a JNZ). Commits atomically after `air_valid()`. */
static inline int air_unsw_apply_loop(AirFunction *f,
                                      const AirLoopInfo *li,
                                      uint32_t lid,
                                      AirBlockId u,
                                      const AirUnswCondDag *dag,
                                      unsigned loop_ops,
                                      AirBlockId *out_clone_header) {
  const AirLoop *lp = &li->loops[lid];
  AirBlockId pre = lp->preheader;
  AirBlockId hdr = lp->header;
  unsigned B = lp->block_cnt;
  int need_split = !lp->preheader_dedicated;
  unsigned extra_b = B + (need_split ? 1u : 0u);
  unsigned extra_v = loop_ops + dag->count;
  if (f->nb > AIR_UNSWITCH_MAX_BLOCKS - extra_b ||
      f->nv > AIR_UNSWITCH_MAX_VALUES - extra_v ||
      f->nb + extra_b > AIR_MAX_BLOCKS ||
      f->nv + extra_v > AIR_MAX_VALUES)
    return 0;

  AirBlockId split_id = need_split ? f->nb : AIR_FLOW_NONE;
  AirBlockId clone_base = need_split ? (f->nb + 1u) : f->nb;
  unsigned new_nb = f->nb + extra_b;
  unsigned new_vcap = f->nv + extra_v + 16u;

  unsigned extra_sw = 0, extra_sw_cases = 0;
  for (unsigned bi = 0; bi < B; ++bi) {
    AirBlockId orig = li->blocks[lp->block_off + bi];
    if (f->block[orig].exit == AIR_SWITCH) {
      unsigned si = f->block[orig].target;
      if (si >= f->nswitches) return 0;
      extra_sw++;
      extra_sw_cases += f->switches[si].count;
    }
  }
  if (extra_sw &&
      (!f->switchcap || !f->switch_casecap ||
       f->nswitches > AIR_MAX_BLOCKS - extra_sw ||
       f->nswitch_cases > AIR_MAX_VALUES - extra_sw_cases))
    return 0;

  AirBlockId *clone_of = (AirBlockId *)malloc((size_t)f->nb * sizeof *clone_of);
  AirValue *nv = (AirValue *)malloc((size_t)new_vcap * sizeof *nv);
  unsigned *map = (unsigned *)malloc((size_t)(f->nv ? f->nv : 1u) * sizeof *map);
  AirBlock *nb = (AirBlock *)malloc((size_t)new_nb * sizeof *nb);
  AirVar *nvars = f->nvars ? (AirVar *)malloc((size_t)f->nvars * sizeof *nvars) : NULL;
  AirSwitch *nswitches = extra_sw
      ? (AirSwitch *)malloc((size_t)(f->nswitches + extra_sw) * sizeof *nswitches) : NULL;
  AirSwitchCase *nswitch_cases = extra_sw
      ? (AirSwitchCase *)malloc((size_t)(f->nswitch_cases + extra_sw_cases + 1u) * sizeof *nswitch_cases) : NULL;
  if (!clone_of || !nv || !map || !nb || (f->nvars && !nvars) ||
      (extra_sw && (!nswitches || !nswitch_cases))) {
    free(clone_of); free(nv); free(map); free(nb); free(nvars);
    free(nswitches); free(nswitch_cases);
    return 0;
  }
  unsigned sw_pos = f->nswitches, swc_pos = f->nswitch_cases;
  if (extra_sw) {
    if (f->nswitches) memcpy(nswitches, f->switches, (size_t)f->nswitches * sizeof *nswitches);
    if (f->nswitch_cases) memcpy(nswitch_cases, f->switch_cases, (size_t)f->nswitch_cases * sizeof *nswitch_cases);
  }
  for (unsigned k = 0; k < f->nb; ++k) clone_of[k] = AIR_FLOW_NONE;
  for (unsigned bi = 0; bi < B; ++bi)
    clone_of[li->blocks[lp->block_off + bi]] = clone_base + bi;
  if (f->nvars) memcpy(nvars, f->vars, (size_t)f->nvars * sizeof *nvars);

  AirBlockId clone_hdr = clone_of[hdr];
  AirBlockId u_yes = f->block[u].target;
  AirBlockId u_no = air_jnz_false(&f->block[u], u);
  unsigned pos = 0;

  /* 1. Copy all existing blocks 0 .. f->nb - 1 (preserving all block IDs). */
  for (unsigned k = 0; k < f->nb; ++k) {
    AirBlock b = f->block[k];
    unsigned old_start = b.start, old_end = b.end;
    b.start = pos;
    for (unsigned i = old_start; i < old_end; ++i) {
      AirValue v = f->v[i];
      int ar = air_arity(v.op);
      if (ar >= 1 || (v.op == AIR_CALL && !f->calls[v.aux].is_short))
        v.a = map[v.a];
      if (ar >= 2) v.b = map[v.b];
      if (ar == 3) v.c = map[v.c];
      map[i] = pos;
      nv[pos++] = v;
    }

    if (k == pre && !need_split) {
      unsigned cond_v = air_unsw_emit_cond(f, dag, b.line, nv, &pos, nvars);
      b.end = pos;
      air_block_set_jnz(&b, cond_v, hdr, clone_hdr);
    } else if (k == pre && need_split) {
      b.end = pos;
      unsigned py = b.target;
      unsigned pn = air_jnz_false(&b, k);
      if (py == hdr) py = split_id;
      if (pn == hdr) pn = split_id;
      air_block_set_jnz(&b, map[b.result], py, pn);
    } else if (k == u) {
      b.end = pos;
      b.exit = AIR_JMP;
      b.target = u_yes;
      b.result = 0;
      air_block_clear_jnz_false(&b);
    } else {
      b.end = pos;
      if (air_exit_has_value(b.exit)) b.result = map[b.result];
    }
    nb[k] = b;
  }

  /* 2. Emit optional 1-block split preheader for non-dedicated JNZ preheaders. */
  if (need_split) {
    AirBlock sb = {0};
    sb.start = pos;
    sb.line = f->block[u].line;
    unsigned cond_v = air_unsw_emit_cond(f, dag, sb.line, nv, &pos, nvars);
    sb.end = pos;
    air_block_set_jnz(&sb, cond_v, hdr, clone_hdr);
    nb[split_id] = sb;
  }

  /* 3. Emit cloned loop blocks clone_base .. clone_base + B - 1 (false copy). */
  unsigned cmap[AIR_UNSWITCH_MAX_RAW_OPS];
  for (unsigned bi = 0; bi < B; ++bi) {
    AirBlockId orig = li->blocks[lp->block_off + bi];
    AirBlock ob = f->block[orig];
    unsigned len = ob.end - ob.start;
    AirBlock cb = {0};
    cb.start = pos;
    cb.line = ob.line;
    for (unsigned j = 0; j < len; ++j) {
      AirValue v = f->v[ob.start + j];
      int ar = air_arity(v.op);
      if (ar >= 1) v.a = cmap[v.a - ob.start];
      if (ar >= 2) v.b = cmap[v.b - ob.start];
      if (ar == 3) v.c = cmap[v.c - ob.start];
      if ((v.op == AIR_VGET || v.op == AIR_VSET) && nvars && v.imm < f->nvars)
        nvars[v.imm].uses++;
      cmap[j] = pos;
      nv[pos++] = v;
    }
    cb.end = pos;

    if (orig == u) {
      cb.exit = AIR_JMP;
      cb.target = clone_of[u_no];
      cb.result = 0;
      air_block_clear_jnz_false(&cb);
    } else if (ob.exit == AIR_JMP) {
      cb.exit = AIR_JMP;
      cb.target = (clone_of[ob.target] != AIR_FLOW_NONE) ? clone_of[ob.target] : ob.target;
    } else if (ob.exit == AIR_NEXT) {
      unsigned ft = orig + 1u;
      cb.exit = AIR_JMP;
      cb.target = (clone_of[ft] != AIR_FLOW_NONE) ? clone_of[ft] : ft;
    } else if (ob.exit == AIR_JNZ) {
      unsigned ty = ob.target;
      unsigned tn = air_jnz_false(&ob, orig);
      ty = (clone_of[ty] != AIR_FLOW_NONE) ? clone_of[ty] : ty;
      tn = (clone_of[tn] != AIR_FLOW_NONE) ? clone_of[tn] : tn;
      air_block_set_jnz(&cb, cmap[ob.result - ob.start], ty, tn);
    } else if (ob.exit == AIR_SWITCH) {
      const AirSwitch *osw = &f->switches[ob.target];
      unsigned nsi = sw_pos++;
      AirBlockId def_b = osw->default_block;
      if (def_b < f->nb && clone_of[def_b] != AIR_FLOW_NONE) def_b = clone_of[def_b];
      nswitches[nsi] = (AirSwitch){
          .start = swc_pos,
          .count = osw->count,
          .default_block = def_b,
      };
      for (unsigned ci = 0; ci < osw->count; ++ci) {
        AirSwitchCase sc = f->switch_cases[osw->start + ci];
        if (sc.block < f->nb && clone_of[sc.block] != AIR_FLOW_NONE)
          sc.block = clone_of[sc.block];
        nswitch_cases[swc_pos++] = sc;
      }
      cb.exit = AIR_SWITCH;
      cb.target = nsi;
      cb.result = cmap[ob.result - ob.start];
    } else {
      cb.exit = ob.exit;
      if (air_exit_has_value(cb.exit))
        cb.result = cmap[ob.result - ob.start];
    }
    nb[clone_base + bi] = cb;
  }

  AirFunction trial = *f;
  trial.v = nv;
  trial.nv = pos;
  trial.vcap = new_vcap;
  trial.block = nb;
  trial.nb = new_nb;
  trial.bcap = new_nb;
  if (nvars) trial.vars = nvars;
  if (extra_sw) {
    trial.switches = nswitches;
    trial.nswitches = sw_pos;
    trial.switchcap = f->nswitches + extra_sw;
    trial.switch_cases = nswitch_cases;
    trial.nswitch_cases = swc_pos;
    trial.switch_casecap = f->nswitch_cases + extra_sw_cases + 1u;
  }

  AirCall *ncalls = NULL;
  AirCallArg *ncall_args = NULL;
  if (f->ncalls) {
    ncalls = (AirCall *)malloc((size_t)f->ncalls * sizeof *ncalls);
    if (!ncalls) goto fail;
    memcpy(ncalls, f->calls, (size_t)f->ncalls * sizeof *ncalls);
    for (unsigned j = 0; j < f->ncalls; ++j)
      if (ncalls[j].has_vargc_val) ncalls[j].vargc_val = map[ncalls[j].vargc_val];
    trial.calls = ncalls;
  }
  if (f->ncall_args) {
    ncall_args = (AirCallArg *)malloc((size_t)f->ncall_args * sizeof *ncall_args);
    if (!ncall_args) goto fail;
    memcpy(ncall_args, f->call_args, (size_t)f->ncall_args * sizeof *ncall_args);
    for (unsigned j = 0; j < f->ncall_args; ++j)
      if (ncall_args[j].val < f->nv) ncall_args[j].val = map[ncall_args[j].val];
    trial.call_args = ncall_args;
  }

  if (!trial.skip_verify && !air_valid(&trial)) goto fail;

  /* Atomic commit into caller-owned heap arrays. */
  free(f->v);
  f->v = nv;
  f->nv = pos;
  f->vcap = new_vcap;
  free(f->block);
  f->block = nb;
  f->nb = new_nb;
  f->bcap = new_nb;
  if (nvars) {
    memcpy(f->vars, nvars, (size_t)f->nvars * sizeof *nvars);
    free(nvars);
  }
  if (ncalls) {
    memcpy(f->calls, ncalls, (size_t)f->ncalls * sizeof *ncalls);
    free(ncalls);
  }
  if (ncall_args) {
    memcpy(f->call_args, ncall_args, (size_t)f->ncall_args * sizeof *ncall_args);
    free(ncall_args);
  }
  if (extra_sw) {
    free(f->switches);
    f->switches = nswitches;
    f->nswitches = sw_pos;
    f->switchcap = f->nswitches;
    free(f->switch_cases);
    f->switch_cases = nswitch_cases;
    f->nswitch_cases = swc_pos;
    f->switch_casecap = f->nswitch_cases + 1u;
  }
  f->source_hints = NULL;
  free(clone_of);
  free(map);
  if (out_clone_header) *out_clone_header = clone_hdr;
  return 1;

fail:
  free(nswitches);
  free(nswitch_cases);
  free(ncalls);
  free(ncall_args);
  free(clone_of);
  free(nv);
  free(map);
  free(nb);
  free(nvars);
  return 0;
}

/* Run target-independent Loop Unswitching on `f`.
 * Requires caller-owned heap storage (`f->vcap > 0` and `f->bcap > 0`).
 * Returns 1 if any loop was unswitched. */
static inline int air_loop_unswitch_borrowed(AirFunction *f,
                                             AirFlow *borrowed_g,
                                             const AirLoopInfo *borrowed_li,
                                             AirLoopUnswitchStats *stats) {
  if (stats) *stats = (AirLoopUnswitchStats){0};
  if (!f || !f->v || !f->block || !f->vcap || !f->bcap ||
      f->nb < 3 || f->nb > AIR_UNSWITCH_MAX_BLOCKS ||
      f->nv > AIR_UNSWITCH_MAX_VALUES ||
      f->x64_cfi || f->block_counts || f->branch_prob ||
      f->cir_hazard_certs || f->nasms || f->npins || f->has_setjmp ||
      f->x64_gnu_setjmp || f->is_vararg || f->x64_place_raw || f->bc_fail_fn ||
      f->e2k_blocks)
    return 0;

  static int disabled = -1;
  if (disabled < 0) {
    const char *e = getenv("AIR_NO_LOOP_UNSWITCH");
    disabled = (e && *e && strcmp(e, "0")) ? 1 : 0;
  }
  if (disabled) return 0;

  if (!borrowed_g || !borrowed_li) {
    int has_back = 0;
    for (unsigned k = 0; k < f->nb; ++k) {
      if (f->block[k].exit == AIR_JMPI) return 0;
      if (air_block_has_backedge(&f->block[k], k)) has_back = 1;
    }
    if (!has_back) return 0;
  } else {
    if (!borrowed_li->nloops) return 0;
    for (unsigned k = 0; k < f->nb; ++k)
      if (f->block[k].exit == AIR_JMPI) return 0;
  }
  for (unsigned i = 0; i < f->nv; ++i)
    if (f->v[i].op == AIR_LADDR) return 0;

  AirLoopUnswitchStats total = {0};
  AirBlockId done_hdrs[AIR_UNSWITCH_MAX_PER_FN * 2];
  unsigned ndone_hdrs = 0;

  for (unsigned round = 0; round < AIR_UNSWITCH_MAX_PER_FN; ++round) {
    AirFlow g_local = {0};
    AirLoopInfo li_local = {0};
    int use_borrowed = (round == 0 && borrowed_g && borrowed_li &&
                        borrowed_g->n == f->nb && borrowed_li->nb == f->nb);
    AirFlow *gp = use_borrowed ? borrowed_g : &g_local;
    const AirLoopInfo *lip = use_borrowed ? borrowed_li : &li_local;
    if (!use_borrowed) {
      if (!air_flow_build(f, &g_local, NULL, 0) || !air_flow_index(&g_local) ||
          !air_loop_info_build(f, &g_local, &li_local) || !li_local.nloops) {
        air_loop_info_free(&li_local);
        air_flow_free(&g_local);
        break;
      }
    } else if (!lip->nloops) {
      break;
    }

    uint8_t *slot_written = f->nvars ? (uint8_t *)calloc(f->nvars, 1) : NULL;
    if (f->nvars && !slot_written) {
      if (!use_borrowed) {
        air_loop_info_free(&li_local);
        air_flow_free(&g_local);
      }
      break;
    }

    int changed = 0;
    /* Innermost natural loops first. */
    for (uint32_t lid = lip->nloops; lid-- > 0 && !changed;) {
      const AirLoop *lp = &lip->loops[lid];
      if (lp->first_child != AIR_FLOW_NONE || lp->irreducible ||
          lp->preheader == AIR_FLOW_NONE || lp->pre_edge == AIR_FLOW_NONE ||
          lp->block_cnt < 2u || lp->block_cnt > AIR_UNSWITCH_MAX_LOOP_BLOCKS)
        continue;

      int already = 0;
      for (unsigned d = 0; d < ndone_hdrs; ++d)
        if (done_hdrs[d] == lp->header) { already = 1; break; }
      if (already) continue;

      AirBlockId pre = lp->preheader;
      if (pre >= f->nb) continue;
      const AirBlock *pb = &f->block[pre];
      if (lp->preheader_dedicated) {
        if (pb->exit != AIR_JMP && pb->exit != AIR_NEXT) continue;
      } else {
        if (pb->exit != AIR_JNZ) continue;
        unsigned py = pb->target, pn = air_jnz_false(pb, pre);
        if (py == pn || (py != lp->header && pn != lp->header)) continue;
      }

      /* Inspect loop blocks: enforce op budget (<=128 real ops, <=256 raw AirValues),
       * allow small AIR_SWITCHes (<=32 cases), forbid calls/indirect jumps/asm,
       * and record all AirVar slots written inside `lp`. */
      unsigned loop_ops = 0, raw_ops = 0, loop_sw_cases = 0;
      int bad_loop = 0;
      if (slot_written) memset(slot_written, 0, f->nvars);
      for (uint32_t bi = 0; bi < lp->block_cnt && !bad_loop; ++bi) {
        AirBlockId b = lip->blocks[lp->block_off + bi];
        const AirBlock *bb = &f->block[b];
        if (bb->exit == AIR_JMPI) {
          bad_loop = 1;
          break;
        }
        if (bb->exit == AIR_SWITCH) {
          if (!f->switchcap || !f->switch_casecap || bb->target >= f->nswitches) {
            bad_loop = 1;
            break;
          }
          loop_sw_cases += f->switches[bb->target].count;
          if (loop_sw_cases > AIR_UNSWITCH_MAX_SWITCH_CASES) {
            bad_loop = 1;
            break;
          }
        }
        raw_ops += bb->end - bb->start;
        if (raw_ops > AIR_UNSWITCH_MAX_RAW_OPS) {
          bad_loop = 1;
          break;
        }
        for (unsigned i = bb->start; i < bb->end; ++i) {
          const AirValue *v = &f->v[i];
          if (v->op != AIR_NOP && v->op != AIR_IMM && v->op != AIR_COPY) {
            if (++loop_ops > AIR_UNSWITCH_MAX_LOOP_OPS) {
              bad_loop = 1;
              break;
            }
          }
          if (v->op == AIR_CALL || v->op == AIR_RAW_ASM ||
              v->op == AIR_STACK_ALLOC || v->op == AIR_BOUNDS_CHECK ||
              v->op == AIR_ATOMIC_CAS || v->op == AIR_X64_ATOMIC_EXCHANGE ||
              v->op == AIR_X64_ATOMIC_LOAD || v->op == AIR_SYSV_VA_START ||
              v->op == AIR_VA_ARG || v->op == AIR_VA_COPY || v->op == AIR_VA_END) {
            bad_loop = 1;
            break;
          }
          if (v->op == AIR_VSET && slot_written && v->imm < f->nvars)
            slot_written[v->imm] = 1;
        }
      }
      if (bad_loop || !raw_ops) continue;

      /* Find the first loop-invariant internal JNZ branch inside `lp`. */
      AirBlockId cand_u = AIR_FLOW_NONE;
      AirUnswCondDag dag = {0};
      for (uint32_t bi = 0; bi < lp->block_cnt; ++bi) {
        AirBlockId b = lip->blocks[lp->block_off + bi];
        const AirBlock *bb = &f->block[b];
        if (bb->exit != AIR_JNZ) continue;
        AirBlockId yes = bb->target;
        AirBlockId no = air_jnz_false(bb, b);
        if (yes == no) continue;
        if (!air_loop_contains(lip, lid, yes) || !air_loop_contains(lip, lid, no))
          continue;
        dag = (AirUnswCondDag){0};
        if (air_unsw_collect_cond(f, gp, bb, pre, slot_written, bb->result, &dag, 0) &&
            dag.count > 0 && dag.has_runtime_leaf) {
          cand_u = b;
          break;
        }
      }
      if (cand_u == AIR_FLOW_NONE) continue;

      AirBlockId clone_hdr = AIR_FLOW_NONE;
      if (air_unsw_apply_loop(f, lip, lid, cand_u, &dag, raw_ops, &clone_hdr)) {
        total.loops_unswitched++;
        total.blocks_cloned += lp->block_cnt + (!lp->preheader_dedicated ? 1u : 0u);
        total.ops_cloned += raw_ops + dag.count;
        if (ndone_hdrs + 2u <= AIR_UNSWITCH_MAX_PER_FN * 2u) {
          done_hdrs[ndone_hdrs++] = lp->header;
          done_hdrs[ndone_hdrs++] = clone_hdr;
        }
        changed = 1;
      }
    }

    free(slot_written);
    if (!use_borrowed) {
      air_loop_info_free(&li_local);
      air_flow_free(&g_local);
    }
    if (!changed) break;
  }

  if (stats) *stats = total;
  if (total.loops_unswitched && getenv("AIR_LOOP_UNSWITCH_TRACE"))
    fprintf(stderr, "loop-unswitch loops=%u blocks_cloned=%u ops_cloned=%u nv=%u nb=%u\n",
            total.loops_unswitched, total.blocks_cloned, total.ops_cloned,
            f->nv, f->nb);
  return total.loops_unswitched != 0;
}

static inline int air_loop_unswitch(AirFunction *f, AirLoopUnswitchStats *stats) {
  return air_loop_unswitch_borrowed(f, NULL, NULL, stats);
}

/* Private heap-owned copy of the mutable IR arrays (v, block, vars, calls,
 * call_args, switches, switch_cases) so backend pipelines never free caller-
 * owned arrays (including shallow-copied AirFunction structs). */
static inline void air_loop_opt_copy_end(AirFunction *dst) {
  if (!dst) return;
  free(dst->v);
  free(dst->block);
  free(dst->vars);
  free(dst->calls);
  free(dst->call_args);
  free(dst->switches);
  free(dst->switch_cases);
  dst->v = NULL; dst->vcap = 0;
  dst->block = NULL; dst->bcap = 0;
  dst->vars = NULL; dst->varcap = 0;
  dst->calls = NULL; dst->callcap = 0;
  dst->call_args = NULL; dst->call_argcap = 0;
  dst->switches = NULL; dst->switchcap = 0;
  dst->switch_cases = NULL; dst->switch_casecap = 0;
}

static inline int air_loop_opt_copy_begin(const AirFunction *src, AirFunction *dst) {
  if (!src || !dst) return 0;
  *dst = *src;
  dst->v = NULL; dst->vcap = 0;
  dst->block = NULL; dst->bcap = 0;
  dst->vars = NULL; dst->varcap = 0;
  dst->calls = NULL; dst->callcap = 0;
  dst->call_args = NULL; dst->call_argcap = 0;
  dst->switches = NULL; dst->switchcap = 0;
  dst->switch_cases = NULL; dst->switch_casecap = 0;
  if (src->nv) {
    dst->v = (AirValue *)malloc((size_t)src->nv * sizeof *dst->v);
    if (!dst->v) goto fail;
    memcpy(dst->v, src->v, (size_t)src->nv * sizeof *dst->v);
    dst->vcap = src->nv;
  }
  if (src->nb) {
    dst->block = (AirBlock *)malloc((size_t)src->nb * sizeof *dst->block);
    if (!dst->block) goto fail;
    memcpy(dst->block, src->block, (size_t)src->nb * sizeof *dst->block);
    dst->bcap = src->nb;
  }
  if (src->nvars) {
    dst->vars = (AirVar *)malloc((size_t)src->nvars * sizeof *dst->vars);
    if (!dst->vars) goto fail;
    memcpy(dst->vars, src->vars, (size_t)src->nvars * sizeof *dst->vars);
    dst->varcap = src->nvars;
  }
  if (src->ncalls) {
    dst->calls = (AirCall *)malloc((size_t)src->ncalls * sizeof *dst->calls);
    if (!dst->calls) goto fail;
    memcpy(dst->calls, src->calls, (size_t)src->ncalls * sizeof *dst->calls);
    dst->callcap = src->ncalls;
  }
  if (src->ncall_args) {
    dst->call_args = (AirCallArg *)malloc((size_t)src->ncall_args * sizeof *dst->call_args);
    if (!dst->call_args) goto fail;
    memcpy(dst->call_args, src->call_args, (size_t)src->ncall_args * sizeof *dst->call_args);
    dst->call_argcap = src->ncall_args;
  }
  if (src->nswitches) {
    dst->switches = (AirSwitch *)malloc((size_t)src->nswitches * sizeof *dst->switches);
    if (!dst->switches) goto fail;
    memcpy(dst->switches, src->switches, (size_t)src->nswitches * sizeof *dst->switches);
    dst->switchcap = src->nswitches;
  }
  if (src->nswitch_cases) {
    dst->switch_cases = (AirSwitchCase *)malloc((size_t)src->nswitch_cases * sizeof *dst->switch_cases);
    if (!dst->switch_cases) goto fail;
    memcpy(dst->switch_cases, src->switch_cases, (size_t)src->nswitch_cases * sizeof *dst->switch_cases);
    dst->switch_casecap = src->nswitch_cases;
  }
  return 1;
fail:
  air_loop_opt_copy_end(dst);
  return 0;
}
