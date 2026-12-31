/* Shared backward may-live dataflow for wide AirVar home allocators.
 * Callers own the use/def construction, eligibility, scratch allocation,
 * and convergence policy. Exactly the explicit CFG successor rules of the
 * legacy x64 and fixed-width RISC allocators are retained. */
#pragma once
#include "block_ir.h"
#include "coproc.h"

/* in/out are initialized by the caller, with at most 16 words (1024 vars) per
 * block. Uses reverse block order and returns true only after a stable pass
 * within max_passes. Partial results remain available on exhaustion. */
static inline int air_cfg_wide_slot_live(const AirFunction *f, unsigned nw,
                                         unsigned max_passes,
                                         const uint64_t *use, const uint64_t *def,
                                         uint64_t *in, uint64_t *out) {
  if (!nw || nw > 16) return 0;
  int cop_conv = 0;
  const AirCoprocOps *cop = air_get_coproc_ops();
  if (cop && cop->slot_live &&
      cop->slot_live(f, nw, max_passes, use, def, in, out, &cop_conv))
    return cop_conv;
  int changed = 1;
  for (unsigned pass = 0; changed && pass < max_passes; pass++) {
    changed = 0;
    for (unsigned kr = f->nb; kr > 0; kr--) {
      unsigned k = kr - 1u;
      const AirBlock *b = &f->block[k];
      uint64_t ot[16] = {0};
      if (b->exit == AIR_NEXT) {
        if (k + 1u < f->nb) {
          const uint64_t *si = in + (size_t)(k + 1u) * nw;
          for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
        }
      } else if (b->exit == AIR_JMP || b->exit == AIR_JNZ) {
        if (b->target < f->nb) {
          const uint64_t *si = in + (size_t)b->target * nw;
          for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
        }
        if (b->exit == AIR_JNZ) {
          unsigned ft = air_jnz_false(b, k);
          if (ft < f->nb) {
            const uint64_t *si = in + (size_t)ft * nw;
            for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
          }
        }
      } else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
        const AirSwitch *sw = &f->switches[b->target];
        if (sw->default_block < f->nb) {
          const uint64_t *si = in + (size_t)sw->default_block * nw;
          for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
        }
        for (unsigned ci = 0; ci < sw->count; ci++) {
          unsigned tgt = f->switch_cases[sw->start + ci].block;
          if (tgt < f->nb) {
            const uint64_t *si = in + (size_t)tgt * nw;
            for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
          }
        }
      }
      uint64_t *ok = out + (size_t)k * nw;
      uint64_t *ik = in + (size_t)k * nw;
      const uint64_t *uk = use + (size_t)k * nw;
      const uint64_t *dk = def + (size_t)k * nw;
      for (unsigned wi = 0; wi < nw; wi++) {
        uint64_t nin = uk[wi] | (ot[wi] & ~dk[wi]);
        if (ok[wi] != ot[wi] || ik[wi] != nin) changed = 1;
        ok[wi] = ot[wi];
        ik[wi] = nin;
      }
    }
  }
  return !changed;
}
