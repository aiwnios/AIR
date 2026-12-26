#pragma once
#include "air_aa.h"

/* Bound both scratch memory and the must-def fixed point. Only the first
 * 512 bytes below the HolyC frame base are eligible. Other disjoint frame
 * accesses are legal, and need not consume any analysis slots. */
enum { X64_FRAME_WORDS = 64, X64_FRAME_BLOCKS = 256, X64_FRAME_VALUES = 4096,
       X64_FRAME_PASSES = 8 };

static int x64_frame_slot(const AirFunction *f, int64_t off) {
  if (off > -8 || off < -8 * X64_FRAME_WORDS ||
      off < -(int64_t)f->frame_size || off % 8) return -1;
  return (int)(-off / 8 - 1);
}

/* This may conservatively count a cold block inside a lexical loop range.
 * It only ranks already-safe candidates; nothing relies on its precision. */
static uint64_t x64_frame_weights(const AirFunction *f, const AirAllocation *a,
                                  unsigned *weights) {
  if (f->has_setjmp || f->frame_size < 8 || f->extra_frame || f->nasms || f->npins || f->bc_fail_fn || !f->nb || f->nb > X64_FRAME_BLOCKS ||
      f->nv > X64_FRAME_VALUES || f->nswitches || f->is_vararg) return 0;
  int loop = 0;
  int ldiff[X64_FRAME_BLOCKS + 1] = {0};
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JMPI || b->exit == AIR_SWITCH) return 0;
    if ((b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target <= k) {
      loop = 1;
      ldiff[b->target]++;
      ldiff[k + 1u]--;
    }
  }
  uint64_t defs[X64_FRAME_BLOCKS], needs[X64_FRAME_BLOCKS], in[X64_FRAME_BLOCKS];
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
        if (!f->calls || v->aux < 0 || (unsigned)v->aux >= f->ncalls) return 0;
        const AirCall *call = &f->calls[v->aux];
        if (call->sysv_ret_abi)
          for (unsigned slot = 0; slot < X64_FRAME_WORDS; slot++)
            if (aa_call_writes_home(call, (AirFrameRange){-8 * (int64_t)(slot + 1), 8, 1}))
              blocked |= UINT64_C(1) << slot;
      }
      if (!a->last[i]) continue;
      if (air_native_frame_address_escapes(f, a, i) || v->op == AIR_LADDR ||
          v->op == AIR_BOUNDS_CHECK ||
          v->op == AIR_WASM_TRY || v->op == AIR_WASM_LONGJMP) return 0;
      if ((v->op != AIR_LOAD && v->op != AIR_STORE) ||
          f->v[v->a].op != AIR_FRAME_ADDR) continue;
      int64_t off = (int64_t)f->v[v->a].imm;
      unsigned width = (unsigned)v->aux & 15u;
      if ((width != 1 && width != 2 && width != 4 && width != 8) ||
          off < -(int64_t)f->frame_size ||
          off > (int64_t)f->neg_span + 16 - width) return 0;
      int slot = x64_frame_slot(f, off);
      if (slot < 0 || width != 8 || (v->aux & 32) ||
          air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) ||
          air_int_width(v->op == AIR_LOAD ? v->type : f->v[v->b].type) != 64) {
        /* Mark exactly the words overlapped by this non-candidate access. */
        if (off < 0 && off >= -8 * X64_FRAME_WORDS - 7) {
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
  if (!mask) return 0;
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
      return mask;
    }
  }
  return 0;
}
