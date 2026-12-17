#pragma once

/* Bound both scratch memory and the must-def fixed point. Only the first
 * 512 bytes below the HolyC frame base are eligible. Other disjoint frame
 * accesses are legal, and need not consume any analysis slots. */
enum { X64_FRAME_WORDS = 64, X64_FRAME_BLOCKS = 96, X64_FRAME_VALUES = 2048,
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
  if (f->frame_size < 8 || f->extra_frame || f->nasms || f->npins || f->bc_fail_fn || !f->nb || f->nb > X64_FRAME_BLOCKS ||
      f->nv > X64_FRAME_VALUES || f->nswitches || f->is_vararg) return 0;
  int loop = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JMPI || b->exit == AIR_SWITCH) return 0;
    loop |= (b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target <= k;
  }
  if (!loop) return 0;
  uint64_t defs[X64_FRAME_BLOCKS], needs[X64_FRAME_BLOCKS], in[X64_FRAME_BLOCKS];
  uint64_t blocked = 0, hot_reads = 0, writes = 0;
  unsigned header = f->nb;
  for (unsigned k = f->nb; k-- > 0;) {
    const AirBlock *b = &f->block[k];
    if ((b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target <= k &&
        b->target < header)
      header = b->target;
    int hot = k >= header;
    uint32_t block_w = f->block_counts ? f->block_counts[k] : (hot ? 8u : 1u);
    defs[k] = needs[k] = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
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
      if (v->op == AIR_STORE) defs[k] |= bit;
      else {
        needs[k] |= bit & ~defs[k];
        if (hot && (!f->block_counts || f->block_counts[k] > 0)) hot_reads |= bit;
      }
    }
    writes |= defs[k];
    if (k == header) header = f->nb;
  }
  uint64_t mask = hot_reads & writes & ~blocked;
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
