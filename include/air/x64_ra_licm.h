/* Unified SSA Loop-Invariant Code Motion for AirCross + x64ra.
 *
 * Operates directly on the pruned AirCross SSA graph after pre-RA e-graph
 * scheduling and before x64ra_prepare/air_cross_lower:
 *   - Discovers natural loops innermost-to-outermost on the shared AirFlow
 *     dominator tree (enabling automatic multi-level hoisting).
 *   - Hoists onto the exact loop entry edge e (pre -> h):
 *       * When pre has a single successor h, hoisted ops emit at the end of pre.
 *       * When pre has multiple successors (e.g. a zero-trip JNZ guard),
 *         air_cross_lower materializes a dedicated split preheader block on e,
 *         so zero-trip / bypass paths execute ZERO hoisted ops, pre's cmp+jcc
 *         fusion stays intact, and entry to h from the preheader is always
 *         unconditional (useful for proved loads in the first-entry prefix).
 *   - Deduplicates identical hoisted pure expressions on the same entry edge.
 *   - Respects x86-64 addressing-mode ([base+disp]) and compare-branch fusion,
 *     and enforces loop register-pressure estimates to avoid adding costly homes for cheap
 *     arithmetic.
 *   - Hoisted intermediates used only by other hoisted ops on the same edge
 *     stay block-local in the preheader (zero cross-block home, zero loop
 *     register consumed); hoisted roots used in the loop become normal
 *     immutable SSA values allocated and verified by x64ra. */
#pragma once
#include "block_cross_ssa.h"
#include "x64_region_freq.h"
#include "x64_phase.h"
#include "block_aa.h"
#include "sort.h"

typedef struct {
  unsigned enter, block;
} X64LicmOrd;
#define X64LICM_ORD_LESS(a, b) ((a).enter < (b).enter)
AIR_DEFINE_SORT(x64licm_sort_ord, X64LicmOrd, X64LICM_ORD_LESS)

static inline int x64licm_safe_div_imm(const AirFunction *f, const AirValue *v) {
  if (v->symbol_kind || v->aux) return 0;
  const AirValue *d = f->v + v->b;
  if (d->op != AIR_IMM || d->symbol_kind || d->aux) return 0;
  unsigned bits = air_int_width(v->type);
  if (!bits) return 0;
  uint64_t mask = bits == 64 ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
  uint64_t div = d->imm & mask;
  int is_signed = (v->op == AIR_SDIV || v->op == AIR_SMOD);
  return div != 0 && (!is_signed || div != mask);
}

static inline int x64licm_pure_cost(const AirFunction *f, const AirValue *v) {
  if (v->vec_bytes || v->type == AIR_SVEC) return -1;
  switch (v->op) {
  case AIR_IMM:
    if (v->aux) return -1;
    /* Only global symbol addresses (RIP-relative lea) are hoisted; plain
       numeric literals are cloned directly by air_cross_lower at use sites. */
    return v->symbol_kind ? 2 : -1;
  case AIR_FRAME_ADDR:
    return (v->symbol_kind || v->aux) ? -1 : 0;
  case AIR_ADD: case AIR_SUB: case AIR_AND: case AIR_OR: case AIR_XOR:
  case AIR_SHL: case AIR_SHR: case AIR_SAR: case AIR_NEG: case AIR_BNOT:
  case AIR_ZERO:
    if (v->symbol_kind || v->aux) return -1;
    return (air_int_width(v->type) || v->type == AIR_BOOL) ? 1 : -1;
  case AIR_SEXT: case AIR_ZEXT:
    if (v->symbol_kind || (v->aux != 1 && v->aux != 2 && v->aux != 4)) return -1;
    return air_int_width(v->type) ? 1 : -1;
  case AIR_ICMP:
    if (v->symbol_kind || (unsigned)v->aux > AIR_CC_UGE) return -1;
    return 1;
  case AIR_SELECT:
    if (v->symbol_kind || v->aux) return -1;
    return (air_int_width(v->type) || v->type == AIR_BOOL) ? 2 : -1;
  case AIR_MUL: case AIR_UMULHI:
    if (v->symbol_kind || v->aux) return -1;
    return air_int_width(v->type) ? 3 : -1;
  case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD:
    return x64licm_safe_div_imm(f, v) ? 8 : -1;
  case AIR_FNEG: case AIR_FABS: case AIR_BITCAST_I2F: case AIR_BITCAST_F2I:
    if (f->x64_no_sse || v->symbol_kind || v->aux) return -1;
    return 1;
  /* A must-execute first iteration does not make rounding or exception
   * state invariant, and moving a possibly trapping op changes which
   * preceding effects occur. Admit only the FP bit operations above. */
  default:
    return -1;
  }
}

/* A movable load must not pass an earlier effect in the first iteration.
 * Tracking the prefix inside a block matters as much as must-execute blocks. */
static inline int x64licm_prefix_barrier(const AirValue *v) {
  switch (v->op) {
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
  case AIR_FSQRT: case AIR_FCMP: case AIR_I2F: case AIR_U2F:
  case AIR_F2I: case AIR_F2U: case AIR_TRAP:
    return 1;
  default:
    return v->op != AIR_VSET && air_has_side_effect(v->op);
  }
}

static inline int x64licm_add_imm32(AirCross *x, const AirValue *v) {
  if (v->op != AIR_ADD || v->aux || v->symbol_kind) return 0;
  unsigned ops[2] = {v->a, v->b};
  for (int k = 0; k < 2; k++) {
    unsigned r = x->value[ops[k] + 1].root;
    if (air_cross_literal(x, r)) {
      int64_t imm = (int64_t)x->f->v[r - 1].imm;
      if (imm >= INT32_MIN && imm <= INT32_MAX) return 1;
    }
  }
  return 0;
}

static inline int x64licm_is_load_write_barrier(const AirValue *v) {
  if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) return 1;
  switch (v->op) {
  case AIR_LOAD: case AIR_VSET:
  case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD:
  case AIR_PREFETCH:
    return 0;
  default:
    /* Unknown effects, including special segment, vector and atomic
     * plumbing, cannot preserve a cached load. Ordinary stores and calls
     * are handled with access/call records by the caller. */
    return air_has_side_effect(v->op) || air_simd_op_is_vec_store(v->op);
  }
}

static inline int x64licm_same_pure_expr(const AirCross *x, unsigned a_id, unsigned b_id) {
  const AirValue *a = x->f->v + a_id - 1;
  const AirValue *b = x->f->v + b_id - 1;
  if (a->op != b->op || a->type != b->type || a->aux != b->aux ||
      a->symbol_kind != b->symbol_kind || a->vec_bytes != b->vec_bytes)
    return 0;
  if (a->op == AIR_LOAD) return 0;
  if (a->op == AIR_IMM || a->op == AIR_FRAME_ADDR) return a->imm == b->imm;
  int ar = air_arity(a->op);
  if (ar == 1) return x->value[a->a + 1].root == x->value[b->a + 1].root;
  if (ar == 2) {
    unsigned ra0 = x->value[a->a + 1].root, rb0 = x->value[a->b + 1].root;
    unsigned ra1 = x->value[b->a + 1].root, rb1 = x->value[b->b + 1].root;
    if (ra0 == ra1 && rb0 == rb1) return 1;
    if (air_op_commutes(a->op, a->aux) && ra0 == rb1 && rb0 == ra1) return 1;
    return 0;
  }
  if (ar == 3)
    return x->value[a->a + 1].root == x->value[b->a + 1].root &&
           x->value[a->b + 1].root == x->value[b->b + 1].root &&
           x->value[a->c + 1].root == x->value[b->c + 1].root;
  return 0;
}

typedef struct { uint32_t next, tag; } X64LicmUse;
typedef struct {
  uint32_t *head;
  X64LicmUse *uses;
  unsigned n, cap;
  int valid, exhausted;
} X64LicmUseIndex;

static inline void x64licm_note_use(unsigned nv, unsigned r, unsigned user, unsigned bits,
    X64LicmUseIndex *index, const uint32_t *cand, uint8_t *flags, unsigned epoch) {
  if (!r || r > nv) return;
  if (!index) {
    if (cand[r] == epoch && (!user || cand[user] != epoch)) flags[r] |= bits;
    return;
  }
  if (index->n == index->cap) {
    index->exhausted = 1;
    return;
  }
  unsigned k = index->n++;
  index->uses[k] = (X64LicmUse){index->head[r], (user << 3) | bits};
  index->head[r] = k + 1u;
}

/* Index stable SSA uses once for subsequent loops. No motion changes liveness
 * or operands; a deduplicated root does invalidate the index. The small /
 * single-loop path retains its allocation-free scan. */
static inline void x64licm_scan_uses(AirCross *x, X64LicmUseIndex *index,
    const uint32_t *cand, uint8_t *flags, unsigned epoch) {
  const AirFunction *f = x->f;
  const AirFlow *g = &x->graph;
  unsigned nv = f->nv;
  for (unsigned b = 0; b < f->nb; b++) {
    if (!g->reachable[b]) continue;
    const AirBlock *bb = f->block + b;
    if (air_exit_has_value(bb->exit))
      x64licm_note_use(nv, x->value[bb->result + 1].root, 0,
                        bb->exit == AIR_JNZ ? 5u : 7u, index, cand, flags, epoch);
    for (unsigned i = bb->start; i < bb->end; i++) {
      if (!(x->live[i + 1] & AIR_CROSS_LIVE)) continue;
      const AirValue *v = f->v + i;
      if ((v->op == AIR_VSET || v->op == AIR_VGET) && x->eligible[v->imm]) continue;
      if (v->op == AIR_CALL) {
        const AirCall *c = aa_call_record(f, v);
        if (c) {
          if (!c->is_short)
            x64licm_note_use(nv, x->value[v->a + 1].root, 0, 7u, index, cand, flags, epoch);
          for (unsigned a = 0; a < c->nargs; a++)
            x64licm_note_use(nv, x->value[f->call_args[c->arg_start + a].val + 1].root,
                              0, 7u, index, cand, flags, epoch);
          if (c->has_vargc_val)
            x64licm_note_use(nv, x->value[c->vargc_val + 1].root, 0, 7u, index, cand, flags, epoch);
        }
        continue;
      }
      int ar = air_arity(v->op);
      unsigned ops[3] = {v->a, v->b, v->c};
      for (int k = 0; k < ar; k++) {
        unsigned bits = (k == 0 && (v->op == AIR_LOAD || v->op == AIR_STORE)) ? 6u : 7u;
        x64licm_note_use(nv, x->value[ops[k] + 1].root, i + 1u, bits, index, cand, flags, epoch);
      }
    }
  }
  for (unsigned k = 0; k < x->ni; k++) {
    const AirCrossInput *in = x->input + k;
    unsigned src[3] = {in->lhs ? 0 : in->value, in->lhs, in->rhs};
    for (int j = 0; j < 3; j++)
      if (src[j]) x64licm_note_use(nv, x->value[src[j]].root, 0, 7u, index, cand, flags, epoch);
  }
}

static inline void x64licm_classify_uses(AirCross *x, X64LicmUseIndex *index,
    unsigned prior_scans, const unsigned *ids, unsigned n, const uint32_t *cand,
    uint8_t *flags, unsigned epoch) {
  unsigned nv = x->f->nv;
  if (!index->valid && !index->exhausted && prior_scans && nv >= 128) {
    if (!index->head) {
      size_t cap = 3u * (size_t)nv + x->f->nb + 2u * (size_t)x->f->ncalls +
                   x->f->ncall_args + 3u * (size_t)x->ni;
      if (cap <= 8u * nv) {
        index->head = malloc(((size_t)nv + 1u) * sizeof *index->head);
        index->uses = malloc(cap * sizeof *index->uses);
        index->cap = (unsigned)cap;
      }
      if (!index->head || !index->uses) index->exhausted = 1;
    }
    if (!index->exhausted) {
      index->n = 0;
      memset(index->head, 0, ((size_t)nv + 1u) * sizeof *index->head);
      x64licm_scan_uses(x, index, NULL, NULL, 0);
      index->valid = !index->exhausted;
    }
  }
  if (!index->valid) {
    x64licm_scan_uses(x, NULL, cand, flags, epoch);
    return;
  }
  for (unsigned i = 0; i < n; i++) {
    unsigned id = ids[i];
    for (unsigned k = index->head[id]; k; k = index->uses[k - 1].next) {
      unsigned tag = index->uses[k - 1].tag, user = tag >> 3;
      if (!user || cand[user] != epoch) flags[id] |= tag & 7u;
      if (flags[id] == 7u) break;
    }
  }
}

static inline int air_cross_licm(AirCross *x, const X64RegionFreq *rf) {
  const AirFunction *f = x->f;
  AirFlow *g = &x->graph;
  if (!x->request || !x->request->use_loop_invariants || !rf || !rf->header ||
      !rf->depth || !g->idom || !f->nb || !f->nv || f->nb > 4096u || f->nv > 65536u)
    return 1;
  for (unsigned j = 0; j < f->nasms; j++)
    if (!air_x64_elf_label(f->asms + j)) return 1;
  unsigned nh = 0;
  for (unsigned b = 0; b < f->nb; b++)
    if (g->reachable[b] && rf->header[b] && rf->depth[b]) nh++;
  if (!nh) return 1;

  unsigned nv = f->nv, nb = f->nb, ne = g->off[g->n], max_id = x->max_id;
  unsigned *headers = malloc((size_t)nh * sizeof *headers);
  X64LicmOrd *members = malloc((size_t)nb * sizeof *members);
  uint32_t *in_loop = calloc(nb, sizeof *in_loop);
  uint32_t *exec_guar = calloc(nb, sizeof *exec_guar);
  uint32_t *cand_mark = calloc((size_t)nv + 1u, sizeof *cand_mark);
  uint32_t *keep_mark = calloc((size_t)nv + 1u, sizeof *keep_mark);
  uint32_t *seen_root = calloc((size_t)max_id + 1u, sizeof *seen_root);
  uint32_t *cands = malloc((size_t)nv * sizeof *cands);
  uint16_t *dag_cost = calloc((size_t)nv + 1u, sizeof *dag_cost);
  uint8_t *cand_is_load = calloc((size_t)nv + 1u, 1);
  uint8_t *use_flags = calloc((size_t)nv + 1u, 1); /* 1=non_addr, 2=non_jnz, 4=ext_use */
  uint32_t *hoist_edge = NULL, *hoist_ehead = NULL, *hoist_etail = NULL, *hoist_next = NULL;
  uint32_t *hoist_pre = NULL, *hoist_map = NULL;
  uint8_t *hoist_ext = NULL;
  X64LicmUseIndex uses = {0};
  unsigned use_scans = 0;
  AirAaFacts fa = {0};
  int fa_ready = 0, fa_ok = 0;
  if (!headers || !members || !in_loop || !exec_guar || !cand_mark || !keep_mark ||
      !seen_root || !cands || !dag_cost || !cand_is_load || !use_flags)
    goto cleanup;

  /* Collect loop headers innermost-to-outermost (descending depth). */
  unsigned hi = 0;
  for (unsigned d = 7; d--;)
    for (unsigned b = 0; b < nb; b++)
      if (g->reachable[b] && rf->header[b] && rf->depth[b] == d && d > 0)
        headers[hi++] = b;
  nh = hi;

  unsigned loop_budget = 64u * (ne + nb + 16u);
  unsigned epoch = 0;
  enum { MAX_LOOP_WRITES = 64 };
  unsigned writes[MAX_LOOP_WRITES];

  for (unsigned hidx = 0; hidx < nh && loop_budget; hidx++) {
    unsigned h = headers[hidx];
    unsigned count = 0;
    AirBlockId pre = AIR_FLOW_NONE;
    if (!air_flow_loop(g, h, &loop_budget, &count, &pre)) continue;
    if (pre >= nb || pre == h || !g->reachable[pre] ||
        f->block[pre].exit == AIR_JMPI || !air_flow_dominates(g, pre, h))
      continue;
    if (count > 512u) continue;
    /* Find the unique edge pre -> h. Duplicate switch cases to h are skipped. */
    unsigned pre_edge = AIR_FLOW_NONE, n_pre_edges = 0;
    for (unsigned e = g->off[pre]; e < g->off[pre + 1]; e++)
      if (g->to[e] == h) { pre_edge = e; n_pre_edges++; }
    if (n_pre_edges != 1u || pre_edge >= ne) continue;
    /* Avoid splitting a block that already has a source branch hint if it's
       not already handled; split_map preserves source hints cleanly. */
    ++epoch;
    for (unsigned j = 0; j < count; j++) {
      unsigned b = g->queue[j];
      in_loop[b] = epoch;
      members[j] = (X64LicmOrd){g->enter[b], b};
    }
    x64licm_sort_ord(members, count);

    /* Entry from pre_edge (either end of unconditional pre, or dedicated split
       preheader block on pre_edge) ALWAYS reaches h unconditionally! */
    {
      unsigned cur = h;
      while (cur < nb && in_loop[cur] == epoch && exec_guar[cur] != epoch) {
        exec_guar[cur] = epoch;
        int stop = 0;
        for (unsigned i = f->block[cur].start; i < f->block[cur].end; i++)
          if ((x->live[i + 1] & AIR_CROSS_LIVE) && x64licm_prefix_barrier(f->v + i)) {
            stop = 1;
            break;
          }
        if (stop || g->off[cur + 1] - g->off[cur] != 1u) break;
        unsigned nxt = g->to[g->off[cur]];
        if (nxt == h || in_loop[nxt] != epoch) break;
        cur = nxt;
      }
    }

    /* Scan loop memory effects and live-in register pressure. */
    int loop_has_call = 0, has_any_write = 0, writes_overflow = 0, frame_calls_write = 0;
    unsigned nwrites = 0;
    unsigned live_cls[2] = {0, 0};
    for (unsigned p = x->head[h]; p; p = x->phi[p].next) {
      unsigned pid = x->phi[p].id;
      if (x->live[pid] && x->value[pid].root == pid) {
        seen_root[pid] = epoch;
        live_cls[!!air_is_xmm_type(x->value[pid].type)]++;
      }
    }
    for (unsigned j = 0; j < count; j++) {
      unsigned b = members[j].block;
      const AirBlock *bb = f->block + b;
      for (unsigned i = bb->start; i < bb->end; i++) {
        if (!(x->live[i + 1] & AIR_CROSS_LIVE)) continue;
        if (hoist_edge && hoist_edge[i + 1]) continue;
        const AirValue *v = f->v + i;
        if (v->op == AIR_CALL) {
          loop_has_call = 1;
          const AirCall *c = aa_call_record(f, v);
          if (!c || !c->mem_read_only) {
            has_any_write = 1;
            writes_overflow = 1;
          }
          if (!c || !c->frame_read_only || c->sysv_ret_abi)
            frame_calls_write = 1;
        } else if (v->op == AIR_STORE && !air_mem_is_volatile(v) &&
                   !air_mem_has_unknown_mode(v)) {
          has_any_write = 1;
          if (nwrites < MAX_LOOP_WRITES) writes[nwrites++] = i;
          else writes_overflow = 1;
        } else if (x64licm_is_load_write_barrier(v)) {
          if (v->op == AIR_RAW_ASM && air_x64_elf_label(f->asms + v->aux)) {
            /* Zero-byte ELF label anchor: no call or memory effect. */
          } else {
            has_any_write = 1;
            writes_overflow = 1;
            frame_calls_write = 1;
            if (v->op == AIR_RAW_ASM) loop_has_call = 1;
          }
        }
        int ar = air_arity(v->op);
        unsigned ops[3] = {v->a, v->b, v->c};
        for (int k = 0; k < ar; k++) {
          unsigned r = x->value[ops[k] + 1].root;
          if (r && r <= max_id && seen_root[r] != epoch && !air_cross_literal(x, r)) {
            unsigned rb = x->value[r].block;
            if (rb < nb && in_loop[rb] != epoch) {
              seen_root[r] = epoch;
              live_cls[!!air_is_xmm_type(x->value[r].type)]++;
            }
          }
        }
        if (v->op == AIR_CALL) {
          const AirCall *c = aa_call_record(f, v);
          if (c) {
            if (!c->is_short) {
              unsigned r = x->value[v->a + 1].root;
              if (r && r <= max_id && seen_root[r] != epoch && !air_cross_literal(x, r) &&
                  x->value[r].block < nb && in_loop[x->value[r].block] != epoch) {
                seen_root[r] = epoch;
                live_cls[!!air_is_xmm_type(x->value[r].type)]++;
              }
            }
            for (unsigned a0 = 0; a0 < c->nargs; a0++) {
              unsigned r = x->value[f->call_args[c->arg_start + a0].val + 1].root;
              if (r && r <= max_id && seen_root[r] != epoch && !air_cross_literal(x, r) &&
                  x->value[r].block < nb && in_loop[x->value[r].block] != epoch) {
                seen_root[r] = epoch;
                live_cls[!!air_is_xmm_type(x->value[r].type)]++;
              }
            }
          }
        }
      }
    }

    /* Forward invariance discovery in dominator preorder across loop blocks. */
    unsigned ncands = 0;
    for (unsigned j = 0; j < count; j++) {
      unsigned b = members[j].block;
      const AirBlock *bb = f->block + b;
      int guar_here = (exec_guar[b] == epoch);
      /* First consider items previously hoisted to an outgoing edge of b (from an inner loop). */
      if (hoist_ehead) {
        for (unsigned oe = g->off[b]; oe < g->off[b + 1]; oe++) {
          if (!hoist_ehead[oe]) continue;
          for (unsigned id = hoist_ehead[oe]; id; id = hoist_next[id]) {
            if (hoist_edge[id] != oe + 1u) continue;
            const AirValue *v = f->v + id - 1;
            /* An inner entry-edge load is no longer in the original
             * effect-order prefix; do not move it across another loop. */
            int cost = x64licm_pure_cost(f, v);
            if (cost < 0) continue;
            int ar = air_arity(v->op);
            unsigned ops[3] = {v->a, v->b, v->c};
            int ok = 1;
            for (int k = 0; k < ar; k++) {
              unsigned r = x->value[ops[k] + 1].root;
              if (!r) { ok = 0; break; }
              if (air_cross_literal(x, r)) continue;
              if (r <= nv && cand_mark[r] == epoch) continue;
              unsigned rb = x->value[r].block;
              if (rb >= nb || in_loop[rb] == epoch || !air_flow_dominates(g, rb, pre)) {
                ok = 0;
                break;
              }
            }
            if (!ok) continue;
            cand_mark[id] = epoch;
            cand_is_load[id] = 0;
            dag_cost[id] = (uint16_t)cost;
            use_flags[id] = 0;
            cands[ncands++] = id;
          }
        }
      }
      for (unsigned i = bb->start; i < bb->end; i++) {
        unsigned id = i + 1u;
        const AirValue *v = f->v + i;
        if (!(x->live[id] & AIR_CROSS_LIVE)) continue;
        if (hoist_edge && hoist_edge[id]) continue;
        int guar_before = guar_here;
        if (guar_here && x64licm_prefix_barrier(v)) guar_here = 0;
        if (x->value[id].root != id || x->value[id].phi) continue;
        int is_load = (v->op == AIR_LOAD);
        int cost = is_load ? 4 : x64licm_pure_cost(f, v);
        if (cost < 0) continue;
        int ar = air_arity(v->op);
        unsigned ops[3] = {v->a, v->b, v->c};
        int ok = 1;
        for (int k = 0; k < ar; k++) {
          unsigned r = x->value[ops[k] + 1].root;
          if (!r) { ok = 0; break; }
          if (air_cross_literal(x, r)) continue;
          if (r <= nv && cand_mark[r] == epoch) continue;
          unsigned rb = x->value[r].block;
          if (rb >= nb || in_loop[rb] == epoch || !air_flow_dominates(g, rb, pre)) {
            ok = 0;
            break;
          }
        }
        if (!ok) continue;
        if (is_load) {
          if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) || v->symbol_kind ||
              v->vec_bytes || v->type == AIR_SVEC)
            continue;
          unsigned width = (unsigned)v->aux & 15u;
          if (width != 1 && width != 2 && width != 4 && width != 8) continue;
          int safe_load = 0;
          if (!has_any_write) {
            if (guar_before) safe_load = 1;
            else {
              int64_t foff = 0;
              if (air_aa_frame_offset(f, v->a, &foff) && foff < 0 &&
                  foff >= -(int64_t)f->frame_size && foff + (int64_t)width <= 0 &&
                  (foff & ((int64_t)width - 1)) == 0)
                safe_load = 1;
            }
          } else if (!writes_overflow) {
            /* There is no alias proof across an opaque write/call or an
             * over-budget write list. In particular, do not build global
             * facts on behalf of the many candidates these loops veto. */
            if (!fa_ready) {
              clock_t start = air_x64_phase_begin();
              fa_ok = air_aa_facts_build(f, &fa);
              fa_ready = 1;
              air_x64_phase_end(start, "ssa-licm-aa", x->request->trace_name,
                                f->nb, f->nv, nwrites, (unsigned)fa_ok);
            }
            if (fa_ok) {
              AirAaAccess la;
              if (air_aa_access(&fa, f, i, &la)) {
                int frame_valid = la.frame_private && la.frame.known &&
                                  la.frame.offset < 0 &&
                                  la.frame.offset >= -(int64_t)f->frame_size &&
                                  la.frame.offset + (int64_t)width <= 0 &&
                                  (la.frame.offset & ((int64_t)width - 1)) == 0;
                if (guar_before || (frame_valid && !frame_calls_write)) {
                  int alias = 0;
                  for (unsigned w = 0; w < nwrites; w++) {
                    AirAaAccess wa;
                    if (!air_aa_access(&fa, f, writes[w], &wa) ||
                        air_aa_access_may_alias(&fa, &la, &wa)) { alias = 1; break; }
                  }
                  if (!alias) safe_load = 1;
                }
              }
            }
          }
          if (!safe_load) continue;
        }
        cand_mark[id] = epoch;
        cand_is_load[id] = (uint8_t)is_load;
        dag_cost[id] = (uint16_t)cost;
        use_flags[id] = 0;
        cands[ncands++] = id;
      }
    }
    if (!ncands) continue;

    /* Classify uses to preserve address/branch folding and count only
     * dependences which survive outside this hoist group. */
    x64licm_classify_uses(x, &uses, use_scans++, cands, ncands, cand_mark, use_flags, epoch);

    /* Propagate DAG cost upward from candidate children with no external uses. */
    for (unsigned k = 0; k < ncands; k++) {
      unsigned id = cands[k];
      const AirValue *v = f->v + id - 1;
      int ar = air_arity(v->op);
      unsigned ops[3] = {v->a, v->b, v->c};
      unsigned extra = 0;
      for (int o = 0; o < ar; o++) {
        unsigned r = x->value[ops[o] + 1].root;
        if (r && r <= nv && cand_mark[r] == epoch && !(use_flags[r] & 4u)) {
          if (extra + dag_cost[r] < 64u) extra += dag_cost[r];
        }
      }
      if (dag_cost[id] + extra < 64u) dag_cost[id] = (uint16_t)(dag_cost[id] + extra);
    }

    /* Strict register-pressure-aware selection: never spill cheap ops!
       Only expensive roots (cost >= 8) may exceed the live-register budget. */
    unsigned hoisted_cls[2] = {0, 0};
    unsigned reg_budget[2] = {loop_has_call ? 4u : 9u, loop_has_call ? 0u : 11u};
    unsigned div_cap = 0;
    for (unsigned k = ncands; k--;) {
      unsigned id = cands[k];
      if (!(use_flags[id] & 4u)) continue;
      const AirValue *v = f->v + id - 1;
      unsigned cost = dag_cost[id];
      if (!cost) continue;
      if (cost <= 1 && x64licm_add_imm32(x, v) && !(use_flags[id] & 1u)) continue;
      if (cost <= 1 && (v->op == AIR_ICMP || v->op == AIR_ZERO) && !(use_flags[id] & 2u))
        continue;
      unsigned cls = !!air_is_xmm_type(v->type);
      if (cost >= 8u) {
        if (live_cls[cls] + hoisted_cls[cls] >= reg_budget[cls] && div_cap >= 2u) continue;
        div_cap++;
      } else {
        if (live_cls[cls] + hoisted_cls[cls] >= reg_budget[cls]) continue;
      }
      keep_mark[id] = epoch;
      hoisted_cls[cls]++;
    }

    /* Pull in all candidate DAG dependencies of kept roots. */
    unsigned nkept = 0;
    for (unsigned k = ncands; k--;) {
      unsigned id = cands[k];
      if (keep_mark[id] != epoch) continue;
      nkept++;
      const AirValue *v = f->v + id - 1;
      int ar = air_arity(v->op);
      unsigned ops[3] = {v->a, v->b, v->c};
      for (int o = 0; o < ar; o++) {
        unsigned r = x->value[ops[o] + 1].root;
        if (r && r <= nv && cand_mark[r] == epoch) keep_mark[r] = epoch;
      }
    }
    if (!nkept) continue;

    if (!hoist_edge) {
      hoist_edge = calloc((size_t)nv + 1u, sizeof *hoist_edge);
      hoist_ehead = calloc((size_t)ne + 1u, sizeof *hoist_ehead);
      hoist_etail = calloc((size_t)ne + 1u, sizeof *hoist_etail);
      hoist_next = calloc((size_t)nv + 1u, sizeof *hoist_next);
      hoist_pre = calloc((size_t)ne + 1u, sizeof *hoist_pre);
      hoist_ext = calloc((size_t)nv + 1u, 1);
      hoist_map = calloc((size_t)nv + 1u, sizeof *hoist_map);
      /* Allocate the entire plan before redirecting any roots or moving
       * definitions. An allocation failure must leave the graph unchanged. */
      if (!hoist_edge || !hoist_ehead || !hoist_etail || !hoist_next || !hoist_pre ||
          !hoist_ext || !hoist_map)
        goto cleanup;
    }
    hoist_pre[pre_edge] = pre;

    for (unsigned k = 0; k < ncands; k++) {
      unsigned id = cands[k];
      if (keep_mark[id] != epoch) continue;
      unsigned dup = 0;
      if (!cand_is_load[id]) {
        unsigned probes = 0;
        for (unsigned q = hoist_ehead[pre_edge]; q && probes < 32u; q = hoist_next[q]) {
          if (hoist_edge[q] != pre_edge + 1u) continue;
          probes++;
          if (q != id && x64licm_same_pure_expr(x, id, q)) { dup = q; break; }
        }
      }
      int fresh = (hoist_edge[id] == 0);
      if (!fresh) {
        unsigned oe = hoist_edge[id] - 1u;
        unsigned prev = 0, cur = hoist_ehead[oe];
        while (cur && cur != id) { prev = cur; cur = hoist_next[cur]; }
        if (cur == id) {
          if (prev) hoist_next[prev] = hoist_next[id];
          else hoist_ehead[oe] = hoist_next[id];
          if (hoist_etail[oe] == id) hoist_etail[oe] = prev;
        }
      }
      if (dup) {
        uses.valid = 0;
        x->value[id].root = dup;
        x->value[id].block = pre;
        hoist_edge[id] = 0;
        hoist_next[id] = 0;
        x->request->licm_hoists++;
        continue;
      }
      hoist_edge[id] = pre_edge + 1u;
      x->value[id].block = pre;
      hoist_next[id] = 0;
      if (hoist_etail[pre_edge]) hoist_next[hoist_etail[pre_edge]] = id;
      else hoist_ehead[pre_edge] = id;
      hoist_etail[pre_edge] = id;
      if (fresh) {
        x->nhoisted++;
        x->request->licm_hoists++;
        if (cand_is_load[id]) x->request->licm_loads++;
      }
    }
  }

  /* Fix up transitive root redirections and compute hoist_ext (whether each
     hoisted value is used outside its own hoist edge's preheader list). */
  if (hoist_edge) {
    for (unsigned id = 1; id <= max_id; id++) {
      unsigned r = x->value[id].root;
      while (r && r <= max_id && x->value[r].root != r) r = x->value[r].root;
      x->value[id].root = r;
    }
    for (unsigned k = 0; k < x->ni; k++) {
      AirCrossInput *in = x->input + k;
      if (in->value && in->value <= max_id) in->value = x->value[in->value].root;
      if (in->lhs && in->lhs <= max_id) in->lhs = x->value[in->lhs].root;
      if (in->rhs && in->rhs <= max_id) in->rhs = x->value[in->rhs].root;
      unsigned src[3] = {in->lhs ? 0 : in->value, in->lhs, in->rhs};
      for (int s = 0; s < 3; s++)
        if (src[s] && src[s] <= nv && hoist_edge[src[s]]) hoist_ext[src[s]] = 1;
    }
    for (unsigned b = 0; b < nb; b++) {
      if (!g->reachable[b]) continue;
      const AirBlock *bb = f->block + b;
      if (air_exit_has_value(bb->exit)) {
        unsigned r = x->value[bb->result + 1].root;
        if (r && r <= nv && hoist_edge[r]) hoist_ext[r] = 1;
      }
      for (unsigned i = bb->start; i < bb->end; i++) {
        if (!(x->live[i + 1] & AIR_CROSS_LIVE)) continue;
        const AirValue *v = f->v + i;
        if (v->op == AIR_VSET && x->eligible[v->imm]) continue;
        if (v->op == AIR_VGET && x->eligible[v->imm]) continue;
        unsigned user_edge = hoist_edge[i + 1];
        if (v->op == AIR_CALL) {
          const AirCall *c = aa_call_record(f, v);
          if (c) {
            if (!c->is_short) {
              unsigned r = x->value[v->a + 1].root;
              if (r && r <= nv && hoist_edge[r]) hoist_ext[r] = 1;
            }
            for (unsigned a0 = 0; a0 < c->nargs; a0++) {
              unsigned r = x->value[f->call_args[c->arg_start + a0].val + 1].root;
              if (r && r <= nv && hoist_edge[r]) hoist_ext[r] = 1;
            }
            if (c->has_vargc_val) {
              unsigned r = x->value[c->vargc_val + 1].root;
              if (r && r <= nv && hoist_edge[r]) hoist_ext[r] = 1;
            }
          }
          continue;
        }
        int ar = air_arity(v->op);
        unsigned ops[3] = {v->a, v->b, v->c};
        for (int k = 0; k < ar; k++) {
          unsigned r = x->value[ops[k] + 1].root;
          if (r && r <= nv && hoist_edge[r] && hoist_edge[r] != user_edge)
            hoist_ext[r] = 1;
        }
      }
    }
    x->hoist_edge = hoist_edge;
    x->hoist_ehead = hoist_ehead;
    x->hoist_etail = hoist_etail;
    x->hoist_next = hoist_next;
    x->hoist_pre = hoist_pre;
    x->hoist_ext = hoist_ext;
    x->hoist_map = hoist_map;
    hoist_edge = hoist_ehead = hoist_etail = hoist_next = hoist_pre = hoist_map = NULL;
    hoist_ext = NULL;
  }

cleanup:
  free(uses.head);
  free(uses.uses);
  if (fa_ready) air_aa_facts_dispose(&fa);
  free(hoist_edge);
  free(hoist_ehead);
  free(hoist_etail);
  free(hoist_next);
  free(hoist_pre);
  free(hoist_ext);
  free(hoist_map);
  free(headers);
  free(members);
  free(in_loop);
  free(exec_guar);
  free(cand_mark);
  free(keep_mark);
  free(seen_root);
  free(cands);
  free(dag_cost);
  free(cand_is_load);
  free(use_flags);
  return 1;
}
