/* Included by x64_icache_layout.h after its cost model. */
#pragma once

typedef struct {
  unsigned off, spent, start;
} AirX64BtbRow;

static inline unsigned air_x64_btb_key(unsigned off) {
  return (off >> 8) & 255u;
}

static inline unsigned air_x64_btb_add(unsigned hits[256], unsigned off, unsigned hot) {
  return hot && hits[air_x64_btb_key(off)]++ != 0;
}

static inline unsigned air_x64_btb_remove(unsigned hits[256], unsigned off, unsigned hot) {
  return hot && --hits[air_x64_btb_key(off)] != 0;
}

static inline AirX64BtbRow air_x64_btb_row(const AirFunction *f,
    unsigned off, unsigned spent, unsigned prev, unsigned k,
    const uint8_t *align, const uint32_t *loop_bytes, const unsigned *entry_pred) {
  unsigned pad = 0;
  if (align[k] && loop_bytes[k])
    pad = air_x64_icache_header_pad_policy(f, prev, k, off, align[k],
                                           loop_bytes[k], spent,
                                           entry_pred && prev != UINT32_MAX && entry_pred[k] == prev);
  return (AirX64BtbRow){off, spent, off + pad};
}

static inline unsigned air_x64_btb_spent(const AirFunction *f, AirX64BtbRow r) {
  return r.spent + ((f->x64_opt_flags & AIR_X64_OPT_ICACHE_ELF_ENTRY) ? r.start - r.off : 0);
}

static inline int air_x64_btb_preserve_fallthrough(const AirFunction *f,
    const unsigned *order, unsigned pos) {
  unsigned u = order[pos], v = order[pos + 1];
  unsigned before = air_x64_icache_falls(f, order[pos - 1], u) +
                    air_x64_icache_falls(f, u, v) +
                    air_x64_icache_falls(f, v, order[pos + 2]);
  unsigned after = air_x64_icache_falls(f, order[pos - 1], v) +
                   air_x64_icache_falls(f, v, u) +
                   air_x64_icache_falls(f, u, order[pos + 2]);
  return after >= before;
}

/* The model counts one conflict per hot target beyond the first in each
 * 256-byte bucket. A swap with no padding changes only two positions; if
 * there is padding, replay from the swap until the absolute offset,
 * padding budget, and previous block agree with the unchanged suffix.
 * This is the same scoring and search order as a full rescan. */
static inline void air_x64_icache_btb_swaps(const AirFunction *f, unsigned *order,
    const double *weight, const uint32_t *sizes, const uint8_t *align,
    const uint32_t *loop_bytes, const uint8_t *hot, const unsigned *entry_pred,
    unsigned *conflict_out, unsigned *moves_out) {
  unsigned nb = f->nb, hits[256] = {0}, off = 0, spent = 0, conflicts = 0, moves = 0;
  int padded = 0;
  if (loop_bytes)
    for (unsigned k = 0; !padded && k < nb; k++) padded = align[k] && loop_bytes[k];
  AirX64BtbRow *rows = padded ? malloc(2u * (size_t)nb * sizeof *rows) : NULL;
  AirX64BtbRow *trial = rows ? rows + nb : NULL;
  if (padded && !rows) {
    air_x64_icache_line_cost_policy(f, order, weight, sizes, align, loop_bytes,
                                   hot, entry_pred, NULL, &conflicts);
    for (unsigned p = 1; conflicts && p + 2 < nb && moves < 16; p++) {
      if (!air_x64_btb_preserve_fallthrough(f, order, p)) continue;
      unsigned u = order[p], v = order[p + 1], c;
      order[p] = v; order[p + 1] = u;
      air_x64_icache_line_cost_policy(f, order, weight, sizes, align, loop_bytes,
                                     hot, entry_pred, NULL, &c);
      if (c < conflicts) { conflicts = c; moves++; }
      else { order[p] = u; order[p + 1] = v; }
    }
    *conflict_out = conflicts; *moves_out = moves;
    return;
  }
  for (unsigned p = 0; p < nb; p++) {
    unsigned k = order[p];
    if (padded) {
      rows[p] = air_x64_btb_row(f, off, spent, p ? order[p - 1] : UINT32_MAX,
                                k, align, loop_bytes, entry_pred);
      off = rows[p].start; spent = air_x64_btb_spent(f, rows[p]);
    }
    conflicts += air_x64_btb_add(hits, off, hot[k]);
    off += sizes[k];
  }
  off = 0;
  for (unsigned p = 1; conflicts && p + 2 < nb && moves < 16; p++) {
    off += sizes[order[p - 1]];
    if (!air_x64_btb_preserve_fallthrough(f, order, p)) continue;
    unsigned u = order[p], v = order[p + 1], c = conflicts;
    if (!padded) {
      if (!hot[u] && !hot[v]) continue;
      c -= air_x64_btb_remove(hits, off, hot[u]);
      c -= air_x64_btb_remove(hits, off + sizes[u], hot[v]);
      c += air_x64_btb_add(hits, off, hot[v]);
      c += air_x64_btb_add(hits, off + sizes[v], hot[u]);
      if (c < conflicts) {
        order[p] = v; order[p + 1] = u; conflicts = c; moves++;
      } else {
        air_x64_btb_remove(hits, off, hot[v]);
        air_x64_btb_remove(hits, off + sizes[v], hot[u]);
        air_x64_btb_add(hits, off, hot[u]);
        air_x64_btb_add(hits, off + sizes[u], hot[v]);
      }
      continue;
    }

    unsigned prev = order[p - 1], next_off = rows[p].off, next_spent = rows[p].spent;
    unsigned end = p;
    for (; end < nb; end++) {
      if (end >= p + 3 && next_off == rows[end].off && next_spent == rows[end].spent)
        break;
      unsigned k = end == p ? v : end == p + 1 ? u : order[end];
      trial[end] = air_x64_btb_row(f, next_off, next_spent, prev, k, align,
                                   loop_bytes, entry_pred);
      next_off = trial[end].start + sizes[k];
      next_spent = air_x64_btb_spent(f, trial[end]);
      prev = k;
      c -= air_x64_btb_remove(hits, rows[end].start, hot[order[end]]);
      c += air_x64_btb_add(hits, trial[end].start, hot[k]);
    }
    if (c < conflicts) {
      memcpy(rows + p, trial + p, (end - p) * sizeof *rows);
      order[p] = v; order[p + 1] = u; conflicts = c; moves++;
    } else {
      for (unsigned i = p; i < end; i++) {
        unsigned k = i == p ? v : i == p + 1 ? u : order[i];
        air_x64_btb_remove(hits, trial[i].start, hot[k]);
        air_x64_btb_add(hits, rows[i].start, hot[order[i]]);
      }
    }
  }
  free(rows);
  *conflict_out = conflicts; *moves_out = moves;
}
