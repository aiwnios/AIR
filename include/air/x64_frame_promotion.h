#pragma once
#include "air_aa.h"

/* Bound both scratch memory and the must-def fixed point. Dense mode covers
 * the first 512 bytes below the frame base; sparse mode tracks up to 64
 * arbitrary 8-byte-aligned negative frame offsets for deeper frames and
 * larger functions (up to 4096 blocks / 32768 values). */
enum { X64_FRAME_WORDS = 64, X64_FRAME_BLOCKS_STK = 256,
       X64_FRAME_BLOCKS = 4096, X64_FRAME_VALUES = 32768,
       X64_FRAME_PASSES = 8 };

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

/* This may conservatively count a cold block inside a lexical loop range.
 * It only ranks already-safe candidates; nothing relies on its precision.
 * When slot_offs and nslots_out are non-NULL, offsets deeper than -512B are
 * tracked sparsely (setting *nslots_out > 0); otherwise *nslots_out is 0 and
 * dense slot numbering applies. */
static uint64_t x64_frame_weights_ex(const AirFunction *f, const AirAllocation *a,
                                     unsigned *weights, int32_t *slot_offs,
                                     unsigned *nslots_out) {
  if (nslots_out) *nslots_out = 0;
  if (f->has_setjmp || f->frame_size < 8 || f->extra_frame || f->nasms || f->npins ||
      f->bc_fail_fn || !f->nb || f->nb > X64_FRAME_BLOCKS ||
      f->nv > X64_FRAME_VALUES || f->nswitches || f->is_vararg) return 0;
  int ldiff_stk[X64_FRAME_BLOCKS_STK + 1];
  uint64_t defs_stk[X64_FRAME_BLOCKS_STK], needs_stk[X64_FRAME_BLOCKS_STK],
           in_stk[X64_FRAME_BLOCKS_STK];
  int *ldiff = ldiff_stk;
  uint64_t *defs = defs_stk, *needs = needs_stk, *in = in_stk;
  int on_heap = f->nb > X64_FRAME_BLOCKS_STK;
  if (on_heap) {
    ldiff = (int *)calloc((size_t)f->nb + 1u, sizeof *ldiff);
    defs = (uint64_t *)calloc((size_t)3 * f->nb, sizeof *defs);
    if (!ldiff || !defs) {
      free(ldiff);
      free(defs);
      return 0;
    }
    needs = defs + f->nb;
    in = needs + f->nb;
  } else {
    memset(ldiff_stk, 0, ((size_t)f->nb + 1u) * sizeof *ldiff_stk);
  }
  int loop = 0;
  uint64_t result = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JMPI || b->exit == AIR_SWITCH) goto out;
    if ((b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target <= k) {
      loop = 1;
      ldiff[b->target]++;
      ldiff[k + 1u]--;
    }
  }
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
  int ldepth = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    ldepth += ldiff[k];
    int hot = ldepth > 0;
    unsigned d = hot ? (ldepth > 4 ? 4u : (unsigned)ldepth) : 0u;
    uint32_t block_w = f->block_counts ? f->block_counts[k] : (1u << (d * 3u));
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
  uint64_t read_cand = loop ? hot_reads : any_reads;
  if (!loop) {
    /* In loop-free functions, only promote non-escaping slots with >= 3
     * accesses (e.g. 1 store + >= 2 loads) so callee-save push/pop pays off. */
    for (unsigned s = 0; s < X64_FRAME_WORDS; s++)
      if (n_ops[s] < 3u) read_cand &= ~(UINT64_C(1) << s);
  }
  uint64_t mask = read_cand & writes & ~blocked;
  if (!mask) goto out;
  /* Start must-def at top except at the only entry. Propagate intersection
   * of predecessor OUT sets (IN union local definitions). Failed convergence
   * is a missed optimization, never a guess about initialized registers. */
  for (unsigned k = 0; k < f->nb; k++) in[k] = k ? mask : 0;
  for (unsigned pass = 0; pass < X64_FRAME_PASSES; pass++) {
    int changed = 0;
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      uint64_t out = in[k] | defs[k];
      if (b->exit == AIR_JMP || b->exit == AIR_JNZ) {
        changed |= (in[b->target] & out) != in[b->target];
        in[b->target] &= out;
      }
      if (b->exit == AIR_NEXT || b->exit == AIR_JNZ) {
        changed |= (in[k+1] & out) != in[k+1];
        in[k+1] &= out;
      }
    }
    if (!changed) {
      for (unsigned k = 0; k < f->nb; k++) mask &= ~(needs[k] & ~in[k]);
      result = mask;
      break;
    }
  }
out:
  if (on_heap) {
    free(ldiff);
    free(defs);
  }
  if (!result && nslots_out) *nslots_out = 0;
  return result;
}

static inline uint64_t x64_frame_weights(const AirFunction *f, const AirAllocation *a,
                                  unsigned *weights) {
  return x64_frame_weights_ex(f, a, weights, NULL, NULL);
}
