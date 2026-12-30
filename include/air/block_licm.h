/* Small, speculative LICM for AIR's block-local SSA. Keep cross-block
 * results in a compiler-owned virtual slot, not a foreign SSA value. */
#pragma once
#include "block_ssa.h" /* certified indirect dispatch CFG admission */
#include "air_aa.h"
#include "pass_state.h"

enum { AIR_LICM_VALUES = 512, AIR_LICM_NODES = 12, AIR_LICM_SLOTS = 24 };

typedef struct {
  int64_t offset;
  unsigned width;
} AirLicmSlot;

typedef struct {
  const AirFunction *f;
  const unsigned char *stable_var;
  const AirLicmSlot *slots;
  unsigned nslots, stable_frame, start, level;
  const AirFlow *graph;
  const AirValueId *writer;
  AirBlockId pre;
  unsigned ids[AIR_LICM_NODES], count, cost, reads, frame_reads, budget;
} AirLicmExpr;

static inline unsigned air_licm_frame_slot(const AirLicmSlot *slots,
                                           unsigned n, uint64_t offset,
                                           unsigned width) {
  AirFrameRange want = {(int64_t)offset, width, 1};
  for (unsigned i = 0; i < n; i++)
    if (air_aa_ranges_equal((AirFrameRange){slots[i].offset, slots[i].width, 1},
                            want))
      return i;
  return n;
}

/* Direct, bounded memory intrinsics consume addresses synchronously and never
 * expose them. A pointer used as data, returned, passed to a call, or used
 * for variable-offset arithmetic still disables frame speculation. Do not
 * infer object boundaries merely from disjoint frame address constants. */
static int air_licm_frame_is_private(const AirFunction *f, const AirAllocation *a) {
  for (unsigned i = 0; i < f->nv; ++i) {
    if (!a->last[i]) continue;
    const AirValue *v = &f->v[i];
    if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) return 0;
    int n = air_arity(v->op);
    if (v->op == AIR_CALL) {
      const AirCall *c = &f->calls[v->aux];
      if ((!c->is_short && f->v[v->a].op == AIR_FRAME_ADDR) ||
          (c->has_vargc_val && f->v[c->vargc_val].op == AIR_FRAME_ADDR)) return 0;
      for (unsigned j = 0; j < c->nargs; j++)
        if (f->v[f->call_args[c->arg_start + j].val].op == AIR_FRAME_ADDR) return 0;
    }
    int bounded = (v->op == AIR_MEMCPY_SMALL || v->op == AIR_MEMSET_SMALL ||
                   v->op == AIR_MEMCMP_SMALL) && v->imm && v->imm <= 128 &&
                  (v->op == AIR_MEMCMP_SMALL || a->last[i] == i + 1);
    if (n >= 1 && f->v[v->a].op == AIR_FRAME_ADDR &&
        v->op != AIR_LOAD && v->op != AIR_STORE && !bounded) return 0;
    if (n >= 2 && f->v[v->b].op == AIR_FRAME_ADDR &&
        !(bounded && (v->op == AIR_MEMCPY_SMALL || v->op == AIR_MEMCMP_SMALL))) return 0;
    if (n == 3 && f->v[v->c].op == AIR_FRAME_ADDR) return 0;
  }
  for (unsigned k = 0; k < f->nb; k++)
    if (air_exit_has_value(f->block[k].exit) &&
        f->v[f->block[k].result].op == AIR_FRAME_ADDR) return 0;
  return 1;
}

/* In aggressive mode consider each candidate load separately. A narrow or
 * unaligned access elsewhere needn't invalidate every stack slot. The proof
 * still rejects any escaping frame address, and overlapping stores kill the
 * individual candidate even when the widths differ. */
static unsigned air_licm_slots(const AirFunction *f, AirAllocation *a,
                                AirLicmSlot *slots, unsigned level) {
  if (level < 2) {
    air_fold_frame_addresses(f, a);
    AirScalarFrameSlot scalar[AIR_LICM_SLOTS];
    unsigned n = air_collect_scalar_frame_slots(f, a, scalar, AIR_LICM_SLOTS, 1);
    for (unsigned i = 0; i < n; i++)
      slots[i] = (AirLicmSlot){scalar[i].offset, 8};
    return n;
  }
  if (!air_licm_frame_is_private(f, a)) return 0;
  unsigned count = 0;
  for (unsigned i = 0; i < f->nv; i++) {
    if (!a->last[i]) continue;
    const AirValue *v = &f->v[i];
    if (count == AIR_LICM_SLOTS || v->op != AIR_LOAD ||
        f->v[v->a].op != AIR_FRAME_ADDR || air_is_float_type(v->type)) continue;
    unsigned width = v->aux & 15;
    int64_t off = (int64_t)f->v[v->a].imm;
    if (width != 1 && width != 2 && width != 4 && width != 8) continue;
    if (off & (width - 1)) continue;
    int local = off >= -(int64_t)f->frame_size && off <= -(int64_t)width;
    int arg = off >= 16 && off <= f->neg_span &&
              off + width <= (int64_t)f->neg_span + 8;
    if (!(local || arg) || air_licm_frame_slot(slots, count, off, width) != count)
      continue;
    slots[count++] = (AirLicmSlot){off, width};
  }
  return count;
}

/* Return arithmetic cost, or -1 for operations we cannot speculate. */
static inline int air_licm_cost(const AirFunction *f, const AirValue *v,
                                unsigned level) {
  switch (v->op) {
  case AIR_LOAD: return air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) ? -1 : 0;
  case AIR_IMM: case AIR_VGET: case AIR_FRAME_ADDR: return 0;
  case AIR_ADD: case AIR_SUB: case AIR_AND: case AIR_OR: case AIR_XOR:
  case AIR_SHL: case AIR_SHR: case AIR_SAR: case AIR_NEG: case AIR_BNOT:
  case AIR_SEXT: case AIR_ZEXT: case AIR_ZERO: case AIR_ICMP: return 1;
  case AIR_MUL: case AIR_UMULHI: return 2;
  case AIR_SELECT: return level >= 2 ? 2 : -1;
  case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD: {
    if (level < 2) return -1;
    const AirValue *d = &f->v[v->b];
    int signed_op = v->op == AIR_SDIV || v->op == AIR_SMOD;
    unsigned bits = air_int_width(v->type);
    if (!bits || d->op != AIR_IMM) return -1;
    uint64_t mask = UINT64_MAX >> (64 - bits);
    uint64_t divisor = d->imm & mask;
    return divisor && (!signed_op || divisor != mask) ? 4 : -1;
  }
  default: return -1;
  }
}

static int air_licm_collect(AirLicmExpr *e, unsigned id) {
  if (id < e->start || !e->budget) return 0;
  e->budget--;
  for (unsigned j = 0; j < e->count; j++)
    if (e->ids[j] == id) return 1;
  if (e->count == AIR_LICM_NODES) return 0;
  const AirValue *v = &e->f->v[id];
  int cost = air_licm_cost(e->f, v, e->level);
  if(e->graph && (v->symbol_kind || v->op==AIR_LOAD || v->op==AIR_SDIV ||
     v->op==AIR_UDIV || v->op==AIR_SMOD || v->op==AIR_UMOD))return 0;
  if (cost < 0 || air_is_float_type(v->type)) return 0;
  if (v->op == AIR_VGET) {
    if(e->graph){
      AirValueId def=e->writer[v->imm];
      if(!def || !air_flow_dominates(e->graph,e->graph->block[def-1],e->pre))return 0;
    }else if (!e->stable_var[v->imm]) return 0;
    e->reads++;
  } else if (v->op == AIR_LOAD) {
    const AirValue *addr = &e->f->v[v->a];
    if (addr->op != AIR_FRAME_ADDR) return 0;
    unsigned slot = air_licm_frame_slot(e->slots, e->nslots, addr->imm,
                                        v->aux & 15);
    if (slot == e->nslots || !(e->stable_frame & (1u << slot))) return 0;
    e->reads++;
    e->frame_reads++;
  }
  int n = air_arity(v->op);
  if (n >= 1 && !air_licm_collect(e, v->a)) return 0;
  if (n >= 2 && !air_licm_collect(e, v->b)) return 0;
  if (n == 3 && !air_licm_collect(e, v->c)) return 0;
  if (e->count == AIR_LICM_NODES) return 0;
  e->ids[e->count++] = id;
  e->cost += cost;
  return 1;
}

/* Generic AIR treats loads as observable. Remove only the original copies
 * of proven-safe loads/divides in `body` whose values the rewritten block
 * no longer needs. Operates directly on AirBlockStore (stable IDs, zero shifts). */
static void air_licm_remove_unused_inputs_bs(AirBlockStore *bs, const AirFunction *f,
                                             unsigned body, const AirLicmExpr *e) {
  const AirBlockSlot *sb = &bs->blocks[body];
  const uint32_t *ids = air_bslot_ids_const(sb);
  unsigned char live_buf[AIR_LICM_VALUES + AIR_LICM_NODES + 64];
  unsigned char *live = bs->nv <= sizeof live_buf
                            ? (memset(live_buf, 0, bs->nv), live_buf)
                            : (unsigned char *)calloc(bs->nv, 1);
  if (!live) return;
  if (air_exit_has_value(sb->exit) && sb->result < bs->nv)
    live[sb->result] = 1;
  for (uint32_t idx = sb->len; idx > 0;) {
    uint32_t id = ids[--idx];
    AirValue *v = &bs->v[id];
    if (!live[id]) {
      if (!air_has_side_effect(v->op)) continue;
      if (v->op == AIR_LOAD || v->op == AIR_SDIV || v->op == AIR_UDIV ||
          v->op == AIR_SMOD || v->op == AIR_UMOD) {
        unsigned j = 0;
        while (j < e->count && e->ids[j] != id) j++;
        if (j < e->count) {
          v->op = AIR_NOP;
          continue;
        }
      }
    }
    if (v->op == AIR_CALL) {
      const AirCall *c = &f->calls[v->aux];
      if (!c->is_short && v->a < bs->nv) live[v->a] = 1;
      for (unsigned j = 0; j < c->nargs; j++) {
        unsigned av = f->call_args[c->arg_start + j].val;
        if (av < bs->nv) live[av] = 1;
      }
      if (c->has_vargc_val && c->vargc_val < bs->nv) live[c->vargc_val] = 1;
    }
    int n = air_arity(v->op);
    if (n >= 1 && v->a < bs->nv) live[v->a] = 1;
    if (n >= 2 && v->b < bs->nv) live[v->b] = 1;
    if (n == 3 && v->c < bs->nv) live[v->c] = 1;
  }
  if (live != live_buf) free(live);
}

/* Hoist one invariant expression onto `pre` inside an AirBlockStore in
 * O(e->count) with ZERO memmove() or call_args[]/block shifting. Existing
 * stable IDs in `body` (and all other blocks) stay valid so multiple hoists
 * compose in a single pass before one O(nv) commit. */
static int air_licm_rewrite_bs(AirBlockStore *bs, AirFunction *f, unsigned pre,
                               unsigned body, const AirLicmExpr *e) {
  unsigned root = e->ids[e->count - 1];
  unsigned slot = f->nvars;
  if (slot >= AIR_MAX_VALUES) return 0;
  if (f->varcap <= slot) {
    unsigned cap = (slot + 1u) * 2u;
    AirVar *v = (AirVar *)realloc(f->vars, cap * sizeof *v);
    if (!v) return 0;
    f->vars = v;
    f->varcap = cap;
  }
  uint32_t mapped[AIR_LICM_NODES];
  int sparse = air_flow_sparse_dispatch(f);
  int pre_line = bs->blocks[pre].line;
  for (unsigned j = 0; j < e->count; j++) {
    AirValue v = bs->v[e->ids[j]];
    int n = air_arity(v.op);
    if (n >= 1) {
      unsigned k = 0;
      while (k < j && e->ids[k] != v.a) k++;
      v.a = mapped[k];
    }
    if (n >= 2) {
      unsigned k = 0;
      while (k < j && e->ids[k] != v.b) k++;
      v.b = mapped[k];
    }
    if (n == 3) {
      unsigned k = 0;
      while (k < j && e->ids[k] != v.c) k++;
      v.c = mapped[k];
    }
    if (sparse) {
      /* This instruction is newly speculated at the preheader; its old
         body line does not describe that PC. Keep source origin at use. */
      v.debug_location = 0;
      v.line = pre_line;
    }
    mapped[j] = air_bstore_append(bs, pre, v);
    if (mapped[j] == AIR_BSTORE_NONE) return 0;
  }
  AirType type = bs->v[root].type;
  uint8_t vb = bs->v[root].vec_bytes;
  uint32_t vset_id = air_bstore_append(bs, pre, (AirValue){
      .op = AIR_VSET, .type = type, .vec_bytes = vb,
      .a = mapped[e->count - 1], .imm = slot, .line = pre_line});
  if (vset_id == AIR_BSTORE_NONE) return 0;
  f->nvars++;
  f->vars[slot] = (AirVar){.type = type, .uses = 2, .vec_bytes = vb};
  for (unsigned j = 0; j < e->count; j++)
    if (bs->v[mapped[j]].op == AIR_VGET) f->vars[bs->v[mapped[j]].imm].uses++;
  AirValue *old = &bs->v[root];
  *old = (AirValue){.op = AIR_VGET, .type = type, .vec_bytes = vb,
                    .imm = slot, .line = old->line,
                    .debug_location = old->debug_location};
  /* Wide candidates are pure. Only the small path can leave dead
   * potentially trapping inputs which require the special cleanup. */
  if (!e->graph) air_licm_remove_unused_inputs_bs(bs, f, body, e);
  return 1;
}

/* Row-stride mode only lifts an integer local times a literal. Do not
 * pull memory, pointer arithmetic, divisions, or FP exceptions across a
 * conditional/zero-trip edge. Keep narrowing extensions (C's usual
 * arithmetic conversions) when cloning the expression. */
static inline int air_licm_scaled_var(const AirFunction *f,const AirValue *v) {
  if(v->op!=AIR_MUL||air_is_float_type(v->type))return 0;
  unsigned operand;
  if(f->v[v->b].op==AIR_IMM)operand=v->a;
  else if(f->v[v->a].op==AIR_IMM)operand=v->b;
  else return 0;
  const AirValue *index=&f->v[operand];
  if(index->op==AIR_ZEXT||index->op==AIR_SEXT)index=&f->v[index->a];
  return index->op==AIR_VGET;
}

/* Mark only address dependencies, never the data being stored. A loop
 * invariant scalar multiply used to generate a pseudo-random value did not
 * repay a longer live range in the heapsort control. Values are ordered SSA
 * within a block, so a single backward traversal suffices. */
static inline void air_licm_address_uses(const AirFunction *f,
                                          const AirAllocation *a,
                                          unsigned char *address) {
  for(unsigned i=f->nv;i;) {
    --i;
    if(!a->last[i])continue;
    const AirValue *v=&f->v[i];
    if(v->op==AIR_LOAD||v->op==AIR_STORE){address[v->a]=1;continue;}
    if(!address[i])continue;
    switch(v->op) {
    case AIR_ADD:case AIR_SUB:case AIR_MUL:case AIR_SHL:
      address[v->a]=address[v->b]=1;break;
    case AIR_SEXT:case AIR_ZEXT:
      address[v->a]=1;break;
    default:break;
    }
  }
}

static inline int air_licm_wide_ps(AirFunction *f, AirAllocation *a, unsigned level,
                                     int scales_only, AirPassState *ps) {
  AirFlow g_local = {0};
  AirFlow *g = &g_local;
  int borrowed = 0;
  int changed = 0;
  AirValueId *writer = NULL;
  uint8_t *hoisted = NULL;
  AirBlockStore bs;
  int bs_init = 0;
  unsigned *targets = NULL, nt = 0;
  int sparse = air_flow_sparse_dispatch(f);
  int indirect = 0;
  if (sparse)
    for (unsigned b = 0; b < f->nb; b++) indirect |= f->block[b].exit == AIR_JMPI;
  if (!f->nvars || f->nv > AIR_MAX_VALUES - AIR_LICM_NODES - 1 || f->nvars >= AIR_MAX_VALUES)
    goto done;
  if (ps) {
    if (sparse) {
      if (!air_flow_safe_mode(f, 1) || !air_ssa_indirect_targets(f, &targets, &nt))
        goto done;
      if (indirect != !!nt) goto done;
      if (!nt)
        for (unsigned i = 0; i < f->nv; i++)
          if (f->v[i].op == AIR_RAW_ASM || f->v[i].op == AIR_LADDR) goto done;
      g = air_ps_flow_targets(ps, targets, nt, 0);
    } else {
      if (!air_flow_safe(f) || f->nasms) goto done;
      for (unsigned i = 0; i < f->nv; i++)
        if (f->v[i].op == AIR_LADDR || f->v[i].op == AIR_RAW_ASM) goto done;
      g = air_ps_flow(ps);
    }
    if (!g || !g->idom) goto done;
    borrowed = 1;
  } else {
    if (!(sparse ? air_flow_dispatch_cfg(f, &g_local, indirect, 0)
                 : air_flow_prepare(f, &g_local)))
      goto done;
  }
  writer = calloc(1, f->nvars * sizeof *writer + (scales_only ? f->nv : 0));
  hoisted = calloc(f->nv ? f->nv : 1u, 1);
  if (!writer || !hoisted)
    goto done;
  air_flow_writers(f, g, writer);
  unsigned char *address = (unsigned char *)(writer + f->nvars);
  if (scales_only)
    air_licm_address_uses(f, a, address);
  unsigned orig_nv = f->nv, orig_nvars = f->nvars;
  unsigned max_hoists = scales_only ? 4u : 16u;
  unsigned nhoisted = 0;
  for (unsigned k = 0; k < f->nb && nhoisted < max_hoists; k++) {
    if (!g->cyclic[k])
      continue;
    AirBlockId pre = g->pre[g->component[k]];
    if (pre>=f->nb) continue; /* never emit a computation in an abstract fan-out hub */
    const AirBlock *b = f->block + k;
    for (unsigned i = b->end; i > b->start && nhoisted < max_hoists;) {
      const AirValue *v = f->v + --i;
      if (hoisted[i] || !a->last[i] || air_licm_cost(f, v, level) <= 0 ||
          (b->exit == AIR_JNZ && i == b->result) ||
          (scales_only && (!address[i] || !air_licm_scaled_var(f, v))))
        continue;
      AirLicmExpr e = {.f = f,
                       .graph = g,
                       .writer = writer,
                       .pre = pre,
                       .start = b->start,
                       .level = level,
                       .budget = 3 * AIR_LICM_NODES};
      if (air_licm_collect(&e, i) && e.reads && e.cost >= 2) {
        int conflict = 0;
        for (unsigned j = 0; j < e.count; j++) {
          unsigned eid = e.ids[j];
          if (eid >= orig_nv || (bs_init && bs.v[eid].op == AIR_NOP) ||
              (hoisted[eid] & 2u)) {
            conflict = 1;
            break;
          }
        }
        if (conflict) continue;
        if (!bs_init) {
          if (!air_bstore_from_fn(&bs, f)) goto done;
          bs_init = 1;
        }
        if (bs.nv > AIR_MAX_VALUES - (e.count + 1u) || f->nvars >= AIR_MAX_VALUES)
          break;
        if (!air_licm_rewrite_bs(&bs, f, pre, k, &e)) break;
        for (unsigned j = 0; j < e.count; j++) hoisted[e.ids[j]] |= 1u;
        hoisted[e.ids[e.count - 1]] |= 2u;
        nhoisted++;
      }
    }
  }
  if (bs_init && nhoisted) {
    if (air_bstore_commit_to_fn(&bs, f)) {
      changed = 1;
      if (ps) air_pass_invalidate(ps, AIR_MUT_VALUES | AIR_MUT_SLOTS);
    } else {
      f->nvars = orig_nvars;
    }
  }
done:
  if (bs_init) air_bstore_free(&bs);
  free(hoisted);
  free(targets);
  free(writer);
  if (!borrowed) air_flow_free(&g_local);
  return changed;
}

static inline int air_licm_wide(AirFunction *f, AirAllocation *a, unsigned level, int scales_only) {
  return air_licm_wide_ps(f, a, level, scales_only, NULL);
}

/* Run after folding/threading and liveness. Multi-hoist single scan via
 * AirBlockStore (zero per-hoist O(nv) memmove or call_args shifting).
 * No new edges, arbitrary loads, FP environment effects or physical pins. */
static __attribute__((noinline)) int air_licm_policy_mode(AirFunction *f, AirAllocation *a,
                                                     unsigned level, int frame_slots, int scales_only) {
  if(f->nb>=2 && (f->nb>AIR_CFG_MAX_BLOCKS || f->nv>AIR_LICM_VALUES ||
     f->nvars>AIR_LICM_VALUES || f->ncall_args>2*AIR_LICM_VALUES ||
     f->nswitch_cases>AIR_LICM_VALUES) &&
     (air_flow_sparse_dispatch(f)||air_flow_enabled()))return air_licm_wide(f,a,level,scales_only);
  if (f->nb < 2 || f->nb > AIR_CFG_MAX_BLOCKS || f->nv > AIR_LICM_VALUES ||
      f->nvars > AIR_LICM_VALUES || f->ncall_args > 2 * AIR_LICM_VALUES ||
      (level < 2 && f->ncalls) ||
      f->npins || f->nasms || (f->nswitches && (level < 2 || f->nswitch_cases > AIR_LICM_VALUES)) ||
      f->bc_fail_fn) return 0;
  int back = 0;
  unsigned switch_budget = AIR_LICM_VALUES;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (air_block_has_backedge(b, k)) back = 1;
    if (b->exit == AIR_SWITCH) {
      /* Several terminators can reuse the same case array. Bound CFG work by
       * actual traversals, not only the number of stored cases. */
      unsigned count = f->switches[b->target].count;
      if (count > switch_budget) return 0;
      switch_budget -= count;
      back = 1; /* Let CFG distinguish a switch backedge from an acyclic one. */
    }
  }
  if (!back) return 0;
  AirCfg cfg;
  if (!air_cfg_analyze(f, &cfg) || !cfg.headers) return 0;
  for (unsigned i = 0; i < f->nv; i++)
    if (f->v[i].op == AIR_LADDR) return 0;

  AirLicmSlot slots[AIR_LICM_SLOTS];
  unsigned ns = frame_slots ? air_licm_slots(f, a, slots, level) : 0;
  uint64_t headers = cfg.headers;
  unsigned char address[AIR_LICM_VALUES];
  unsigned char hoisted[AIR_LICM_VALUES] = {0};
  if(scales_only){
    memset(address,0,f->nv);
    air_licm_address_uses(f,a,address);
  }
  AirBlockStore bs;
  int bs_init = 0;
  unsigned orig_nv = f->nv, orig_nvars = f->nvars;
  unsigned max_hoists = scales_only ? 4u : 8u;
  unsigned nhoisted = 0;
  int ret_code = 0;
  unsigned attempts = level >= 2 ? 64 : 32;
  while (headers && attempts && nhoisted < max_hoists) {
    unsigned h = air_cfg_take(&headers), pre = cfg.entry_pred[h];
    if (pre == AIR_CFG_NO_BLOCK) continue;
    /* A conditional entry also works: speculated operations cannot trap
     * and writing a fresh virtual slot is unobservable on the bypass. */
    uint64_t loop = cfg.members[h], scan;
    unsigned char stable_var[AIR_LICM_VALUES] = {0};
    unsigned initialized = 0, modified = 0, read_only_calls = 0;
    scan = loop | air_cfg_dominator_chain(&cfg, pre);
    while (scan) {
      unsigned k = air_cfg_take(&scan);
      int inside = (loop & air_cfg_bit(k)) != 0;
      for (unsigned i = f->block[k].start; i < f->block[k].end; i++) {
        const AirValue *v = &f->v[i];
        if (!a->last[i]) continue;
        if (v->op == AIR_VSET && v->imm < orig_nvars) stable_var[v->imm] |= inside ? 2 : 1;
        /* Calls never access compiler-owned virtual slots. They may change
         * memory, so a call inside this loop disables frame-load speculation. */
        if (inside && v->op == AIR_CALL) {
          if (level >= 3 && !f->calls[v->aux].sysv_ret_abi &&
              (f->calls[v->aux].frame_read_only || f->calls[v->aux].mem_read_only))
            read_only_calls++;
          else modified = UINT32_MAX;
        }
        if (ns) {
          unsigned raddr[3], rw[3], nr = 0, wa = 0, ww = 0;
          int hw = 0;
          int64_t off = 0;
          if (v->op == AIR_STORE && air_aa_frame_offset(f, v->a, &off)) {
            ww = (unsigned)v->aux & 15u;
            hw = 1;
          } else if (air_aa_wide_op_raw(f, v, raddr, rw, &nr, &wa, &ww, &hw)) {
            if (hw && !air_aa_frame_offset(f, wa, &off)) hw = 0;
          } else if (inside &&
                     (air_simd_op_is_vec_store(v->op) ||
                      v->op == AIR_MEMSET_SMALL || v->op == AIR_MEMCPY_SMALL)) {
            modified = UINT32_MAX;
          }
          if (hw) {
            AirFrameRange access = {off, ww, 1};
            for (unsigned slot = 0; slot < ns; slot++) {
              int64_t base = slots[slot].offset;
              AirFrameRange slot_range = {base, slots[slot].width, 1};
              if (inside) {
                if (air_aa_ranges_overlap(access, slot_range))
                  modified |= 1u << slot;
              } else if (air_aa_ranges_contains(access, slot_range) &&
                         (base < 0 || (v->op == AIR_STORE && k == 0 && f->v[v->b].op == AIR_ARG))) {
                initialized |= 1u << slot;
              }
            }
          }
        }
      }
    }
    for (unsigned i = 0; i < orig_nvars; i++) stable_var[i] = stable_var[i] == 1;
    while (loop && attempts && nhoisted < max_hoists) {
      unsigned body = air_cfg_take(&loop);
      const AirBlock *b = &f->block[body];
      for (unsigned i = b->end; i > b->start && attempts && nhoisted < max_hoists;) {
        --i;
        if (hoisted[i] || !a->last[i] || air_licm_cost(f, &f->v[i], level) <= 0 ||
            (b->exit == AIR_JNZ && i == b->result)) continue;
        /* In a private C call-bearing loop consider only scaled indices:
         * otherwise the outer loops consume the bounded attempt budget on
         * unrelated arithmetic before we reach the inner dot product. */
        if (scales_only && (!address[i] || !air_licm_scaled_var(f,&f->v[i]))) continue;
        attempts--;
        AirLicmExpr e = {.f = f, .stable_var = stable_var, .slots = slots,
                        .nslots = ns, .stable_frame = initialized & ~modified,
                        .start = b->start, .level = level, .budget = 3 * AIR_LICM_NODES};
        if (air_licm_collect(&e, i) && e.reads &&
            (e.cost >= 2 || (level >= 2 && e.frame_reads))) {
          int conflict = 0;
          for (unsigned j = 0; j < e.count; j++) {
            unsigned eid = e.ids[j];
            if (eid >= orig_nv || (bs_init && bs.v[eid].op == AIR_NOP) ||
                (hoisted[eid] & 2u)) {
              conflict = 1;
              break;
            }
          }
          if (conflict) continue;
          if (!bs_init) {
            if (!air_bstore_from_fn(&bs, f)) { f->nvars = orig_nvars; return 0; }
            bs_init = 1;
          }
          if (!air_licm_rewrite_bs(&bs, f, pre, body, &e)) goto commit;
          for (unsigned j = 0; j < e.count; j++) hoisted[e.ids[j]] |= 1u;
          hoisted[e.ids[e.count - 1]] |= 2u;
          nhoisted++;
          if (read_only_calls && e.frame_reads) ret_code = 2;
          else if (!ret_code) ret_code = 1;
        }
      }
    }
  }
commit:
  if (bs_init) {
    if (nhoisted) {
      if (!air_bstore_commit_to_fn(&bs, f)) {
        f->nvars = orig_nvars;
        ret_code = 0;
      }
    }
    air_bstore_free(&bs);
  }
  return ret_code;
}

/* Preserve callers' independent memory-speculation and cost policies. */
static inline int air_licm_policy_ps(AirFunction *f, AirAllocation *a,
                                     unsigned level, int frame_slots, int scales_only,
                                     AirPassState *ps) {
  if (ps && f->nb >= 2 && (f->nb > AIR_CFG_MAX_BLOCKS || f->nv > AIR_LICM_VALUES ||
      f->nvars > AIR_LICM_VALUES || f->ncall_args > 2 * AIR_LICM_VALUES ||
      f->nswitch_cases > AIR_LICM_VALUES) &&
      (air_flow_sparse_dispatch(f) || air_flow_enabled()))
    return air_licm_wide_ps(f, a, level, scales_only, ps);
  if (ps && (ps->valid & AIR_CACHE_ANALYSIS) && !ps->analysis.has_backedge)
    return 0;
  int res = air_licm_policy_mode(f, a, level, frame_slots, scales_only);
  if (res && ps) air_pass_invalidate(ps, AIR_MUT_VALUES | AIR_MUT_SLOTS);
  return res;
}

static inline int air_licm_policy(AirFunction *f, AirAllocation *a,
                                  unsigned level, int frame_slots) {
  return air_licm_policy_mode(f,a,level,frame_slots,0);
}

/* The existing embedded policy retains its separate proven-frame modes. */
static inline int air_licm(AirFunction *f, AirAllocation *a, unsigned level) {
  return air_licm_policy(f, a, level, 1);
}
