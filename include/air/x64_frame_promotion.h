#pragma once
#include "air_aa.h"
#include "x64_region_freq.h"

/* Bound both scratch memory and the must-def fixed point. Dense mode covers
 * the first 512 bytes below the frame base; sparse mode tracks up to 64
 * arbitrary 8-byte-aligned negative frame offsets for deeper frames and
 * larger functions (up to 4096 blocks / 32768 values). */
enum { X64_FRAME_WORDS = 64, X64_FRAME_BLOCKS_STK = 256,
       X64_FRAME_BLOCKS = 16384, X64_FRAME_VALUES = 262144 };

static int x64_frame_slot(const AirFunction *f, int64_t off) {
  if (off > -8 || off < -8 * X64_FRAME_WORDS ||
      off < -(int64_t)f->frame_size || off % 8) return -1;
  return (int)(-off / 8 - 1);
}

static int x64_frame_slot_sparse(const int32_t *slot_offs, unsigned nslots,
                                 int64_t off) {
  if (off > -8 || off < INT32_MIN || off % 8) return -1;
  int32_t o32 = (int32_t)off;
  for (unsigned s = 0; s < nslots; s++)
    if (slot_offs[s] == o32) return (int)s;
  return -1;
}

/* When slot_offs and nslots_out are non-NULL, offsets deeper than -512B are
 * tracked sparsely (setting *nslots_out > 0); otherwise *nslots_out is 0 and
 * dense slot numbering applies. */
static uint64_t x64_frame_weights_cached(const AirFunction *f, const AirAllocation *a,
                                     unsigned *weights, int32_t *slot_offs,
                                     unsigned *nslots_out,const AirFlow *cached,const unsigned *flow_weight) {
  if (nslots_out) *nslots_out = 0;
  if (f->has_setjmp || f->frame_size < 8 || f->extra_frame || f->nasms || f->npins ||
      f->bc_fail_fn || !f->nb || f->nb > X64_FRAME_BLOCKS ||
      f->nv > X64_FRAME_VALUES || f->is_vararg) return 0;
  AirFlow g;
  if(cached)g=*cached;else if(!x64_region_flow_build(f,&g))return 0;
  uint64_t scratch[2 * X64_FRAME_BLOCKS_STK];
  uint8_t depth_stk[X64_FRAME_BLOCKS_STK];
  uint64_t result = 0;
  uint64_t *defs = scratch;
  uint8_t *depth = depth_stk;
  if (f->nb > X64_FRAME_BLOCKS_STK) {
    defs = (uint64_t *)malloc((size_t)f->nb * (2 * sizeof *defs + 1));
    if (!defs) goto out;
    depth = (uint8_t *)(defs + 2 * f->nb);
  }
  uint64_t *needs = defs + f->nb;
  if(!flow_weight)air_loop_depths(&g,depth,6u);
  int loop = 0;
  /* Optional discovery pass: switch to sparse mode only when at least one
   * eligible 8-byte frame access lies below -512B. */
  unsigned nslots = 0;
  int sparse = 0;
  if (slot_offs && nslots_out && f->frame_size > 8 * X64_FRAME_WORDS) {
    int need_sparse = 0;
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      for (unsigned i = b->start; i < b->end; i++) {
        if (!a->last[i]) continue;
        const AirValue *v = &f->v[i];
        if ((v->op != AIR_LOAD && v->op != AIR_STORE) ||
            f->v[v->a].op != AIR_FRAME_ADDR) continue;
        int64_t off = (int64_t)f->v[v->a].imm;
        unsigned width = (unsigned)v->aux & 15u;
        if (width != 8 || (v->aux & 32) || off > -8 || off < -(int64_t)f->frame_size ||
            off < INT32_MIN || off % 8 ||
            air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) ||
            air_int_width(v->op == AIR_LOAD ? v->type : f->v[v->b].type) != 64)
          continue;
        if (off < -8 * X64_FRAME_WORDS) need_sparse = 1;
        if (x64_frame_slot_sparse(slot_offs, nslots, off) < 0 && nslots < X64_FRAME_WORDS)
          slot_offs[nslots++] = (int32_t)off;
      }
    }
    if (need_sparse && nslots > 0) {
      sparse = 1;
      *nslots_out = nslots;
    } else {
      nslots = 0;
    }
  }
  uint64_t blocked = 0, hot_reads = 0, any_reads = 0, writes = 0;
  uint8_t n_ops[X64_FRAME_WORDS] = {0};
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    int hot = flow_weight ? 0 : depth[k] != 0;
    loop |= hot;
    uint32_t block_w = flow_weight ? flow_weight[k] : x64_home_weight(f, k, depth);
    defs[k] = needs[k] = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      /* Aggregate results write the caller's frame in the emitter, not
       * through an explicit AIR_STORE, even for read-only callees. Never
       * promote overlapping words; disjoint words remain eligible. */
      if (v->op == AIR_CALL) {
        if (!f->calls || v->aux < 0 || (unsigned)v->aux >= f->ncalls) goto out;
        const AirCall *call = &f->calls[v->aux];
        if (call->sysv_ret_abi) {
          unsigned lim = sparse ? nslots : X64_FRAME_WORDS;
          for (unsigned slot = 0; slot < lim; slot++) {
            int64_t so = sparse ? (int64_t)slot_offs[slot] : -8 * (int64_t)(slot + 1);
            if (aa_call_writes_home(call, (AirFrameRange){so, 8, 1}))
              blocked |= UINT64_C(1) << slot;
          }
        }
      }
      /* x64_plan_addresses can kill a->last[i] while folding AIR_ADD(FRAME_ADDR, ...)
       * into an X64AddrPlan (marking a->spill[i] with X64_DISP/INDEX/SCALED/STRUCT_ADDRESS,
       * all < -1 and != AIR_FRAME_FOLDED). Never promote frame slots past such accesses. */
      if (v->op == AIR_FRAME_ADDR && a->spill[i] != AIR_FRAME_FOLDED &&
          (a->last[i] || a->spill[i] < -1)) goto out;
      if (!a->last[i]) continue;
      if (air_native_frame_address_escapes(f, a, i) || v->op == AIR_LADDR ||
          v->op == AIR_BOUNDS_CHECK ||
          v->op == AIR_WASM_TRY || v->op == AIR_WASM_LONGJMP) goto out;
      if ((v->op != AIR_LOAD && v->op != AIR_STORE) ||
          f->v[v->a].op != AIR_FRAME_ADDR) continue;
      int64_t off = (int64_t)f->v[v->a].imm;
      unsigned width = (unsigned)v->aux & 15u;
      if ((width != 1 && width != 2 && width != 4 && width != 8) ||
          off < -(int64_t)f->frame_size ||
          off > (int64_t)f->neg_span + 16 - width) goto out;
      int slot = sparse ? x64_frame_slot_sparse(slot_offs, nslots, off)
                        : x64_frame_slot(f, off);
      if (slot < 0 || width != 8 || (v->aux & 32) ||
          air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) ||
          air_int_width(v->op == AIR_LOAD ? v->type : f->v[v->b].type) != 64) {
        /* Mark exactly the words overlapped by this non-candidate access. */
        if (sparse) {
          int64_t a_end = off + (int64_t)width;
          for (unsigned s = 0; s < nslots; s++) {
            int64_t so = (int64_t)slot_offs[s];
            if (off < so + 8 && a_end > so)
              blocked |= UINT64_C(1) << s;
          }
        } else if (off < 0 && off >= -8 * X64_FRAME_WORDS - 7) {
          int64_t first = off < -8 * X64_FRAME_WORDS ? -8 * X64_FRAME_WORDS : off;
          int64_t end = off + width;
          if (end > 0) end = 0;
          for (int64_t o = first; o < end; ) {
            unsigned word = (unsigned)(-o - 1) / 8;
            blocked |= UINT64_C(1) << word;
            o = -(int64_t)word * 8;
          }
        }
        continue;
      }
      uint64_t bit = UINT64_C(1) << (unsigned)slot;
      weights[slot] = air_pgo_add_sat(weights[slot], block_w);
      if (n_ops[slot] < 255u) n_ops[slot]++;
      if (v->op == AIR_STORE) defs[k] |= bit;
      else {
        needs[k] |= bit & ~defs[k];
        any_reads |= bit;
        if (hot && (!f->block_counts || f->block_counts[k] > 0)) hot_reads |= bit;
      }
    }
    writes |= defs[k];
  }
  /* A unified bank prices all alias-safe, must-defined frame objects.
   * Standalone promotion retains its historical separate profitability gate. */
  uint64_t read_cand = flow_weight ? any_reads : hot_reads;
  if (!flow_weight && (!loop || !f->block_counts)) {
    /* Three accesses can amortize a save/restore in straight-line code.
     * With loops, also let unrolled code compete once it has as many
     * accesses as one first-level loop use. Respect measured cold paths. */
    unsigned minimum = loop ? 8u : 3u;
    for (unsigned s = 0; s < X64_FRAME_WORDS; s++)
      if (n_ops[s] >= minimum) read_cand |= any_reads & (UINT64_C(1) << s);
  }
  uint64_t mask = read_cand & writes & ~blocked;
  if (!mask) goto out;
  /* A read before a local store needs a definition on every incoming
   * path. Walk predecessors (including switch cases and defaults) until a
   * store kills the need. Any bit reaching entry is uninitialized on some
   * path. Each queued change adds at least one of the 64 bits. */
  unsigned top = 0;
  for (unsigned k = 0; k < g.n; k++)
    if (g.reachable[k] && (needs[k] & mask)) air_flow_push(&g, &top, k);
  while (top) {
    unsigned k = g.queue[--top];
    g.queued[k] = 0;
    if (!k) continue;
    for (unsigned e = g.roff[k]; e < g.roff[k + 1]; e++) {
      unsigned p = g.from[e];
      uint64_t add = needs[k] & mask & ~defs[p] & ~needs[p];
      if (!add || !g.reachable[p]) continue;
      needs[p] |= add;
      air_flow_push(&g, &top, p);
    }
  }
  result = mask & ~needs[0];
out:
  if (defs != scratch) free(defs);
  if(!cached)air_flow_free(&g);
  if (!result && nslots_out) *nslots_out = 0;
  return result;
}

static inline uint64_t x64_frame_weights_ex(const AirFunction *f,const AirAllocation *a,
                                      unsigned *weights,int32_t *offs,unsigned *n) {
  return x64_frame_weights_cached(f,a,weights,offs,n,NULL,NULL);
}
static inline uint64_t x64_frame_weights(const AirFunction *f, const AirAllocation *a,
                                  unsigned *weights) {
  return x64_frame_weights_ex(f, a, weights, NULL, NULL);
}
