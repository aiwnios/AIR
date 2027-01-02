/* CPU SIMD-accelerated AirCoprocOps provider for dense liveness fixpoints
 * and boolean interference matrix construction I = (ACT^T * ACT) > 0.
 *
 * Uses portable GCC/Clang 256-bit vector extensions (compiling cleanly to
 * AVX2 vpor/vpandn/vptest on x86-64, 2x NEON vorr/vbic on AArch64, VX vo/vnc
 * on s390x, and scalar uint64x4 elsewhere) so dense graphs <= 256 slots run
 * vectorized on every host CPU while huge graphs fall back to sparse walks. */
#pragma once
#include "block_ir.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
typedef uint64_t AirSimdU64x4 __attribute__((vector_size(32)));
#endif

static inline void air_cpu_simd_or4(uint64_t dst[4], const uint64_t src[4]) {
#if defined(__GNUC__) || defined(__clang__)
  AirSimdU64x4 a, b;
  memcpy(&a, dst, 32);
  memcpy(&b, src, 32);
  a |= b;
  memcpy(dst, &a, 32);
#else
  dst[0] |= src[0]; dst[1] |= src[1]; dst[2] |= src[2]; dst[3] |= src[3];
#endif
}

static inline int air_cpu_simd_update_in4(uint64_t in_row[4],
                                          const uint64_t use_row[4],
                                          const uint64_t out_row[4],
                                          const uint64_t def_row[4]) {
#if defined(__GNUC__) || defined(__clang__)
  AirSimdU64x4 oldv, uv, ov, dv, nv;
  memcpy(&oldv, in_row, 32);
  memcpy(&uv, use_row, 32);
  memcpy(&ov, out_row, 32);
  memcpy(&dv, def_row, 32);
  nv = uv | (ov & ~dv);
  AirSimdU64x4 diff = nv ^ oldv;
  uint64_t d[4];
  memcpy(d, &diff, 32);
  if ((d[0] | d[1] | d[2] | d[3]) == 0) return 0;
  memcpy(in_row, &nv, 32);
  return 1;
#else
  uint64_t n0 = use_row[0] | (out_row[0] & ~def_row[0]);
  uint64_t n1 = use_row[1] | (out_row[1] & ~def_row[1]);
  uint64_t n2 = use_row[2] | (out_row[2] & ~def_row[2]);
  uint64_t n3 = use_row[3] | (out_row[3] & ~def_row[3]);
  if (n0 == in_row[0] && n1 == in_row[1] && n2 == in_row[2] && n3 == in_row[3])
    return 0;
  in_row[0] = n0; in_row[1] = n1; in_row[2] = n2; in_row[3] = n3;
  return 1;
#endif
}

static inline int air_cpu_coproc_slot_live(const AirFunction *f, unsigned nw,
                                           unsigned max_passes,
                                           const uint64_t *use, const uint64_t *def,
                                           uint64_t *in, uint64_t *out,
                                           int *converged_out) {
  if (!f || !f->nb || !nw || nw > 4u || f->nb > 1024u) return 0;
  for (unsigned k = 0; k < f->nb; k++)
    if (f->block[k].exit == AIR_JMPI) return 0;
  unsigned nb = f->nb;
  memset(in, 0, (size_t)nb * nw * sizeof(uint64_t));
  memset(out, 0, (size_t)nb * nw * sizeof(uint64_t));
  int converged = 0;
  for (unsigned pass = 0; pass < max_passes; pass++) {
    int changed = 0;
    for (unsigned k = nb; k-- > 0;) {
      const AirBlock *b = &f->block[k];
      uint64_t o[4] = {0, 0, 0, 0};
      if (b->exit == AIR_NEXT && k + 1u < nb) {
        for (unsigned w = 0; w < nw; w++) o[w] |= in[(k + 1u) * nw + w];
      } else if (b->exit == AIR_JMP && b->target < nb) {
        for (unsigned w = 0; w < nw; w++) o[w] |= in[b->target * nw + w];
      } else if (b->exit == AIR_JNZ) {
        unsigned t0 = b->target, t1 = air_jnz_false(b, k);
        if (t0 < nb) for (unsigned w = 0; w < nw; w++) o[w] |= in[t0 * nw + w];
        if (t1 < nb) for (unsigned w = 0; w < nw; w++) o[w] |= in[t1 * nw + w];
      } else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
        const AirSwitch *sw = &f->switches[b->target];
        if (sw->default_block < nb)
          for (unsigned w = 0; w < nw; w++) o[w] |= in[sw->default_block * nw + w];
        for (unsigned j = 0; j < sw->count; j++) {
          unsigned t = f->switch_cases[sw->start + j].block;
          if (t < nb) for (unsigned w = 0; w < nw; w++) o[w] |= in[t * nw + w];
        }
      }
      for (unsigned w = 0; w < nw; w++) out[k * nw + w] = o[w];
      if (nw == 4u) {
        changed |= air_cpu_simd_update_in4(&in[k * 4u], &use[k * 4u], o, &def[k * 4u]);
      } else {
        for (unsigned w = 0; w < nw; w++) {
          uint64_t nv = use[k * nw + w] | (o[w] & ~def[k * nw + w]);
          if (nv != in[k * nw + w]) { in[k * nw + w] = nv; changed = 1; }
        }
      }
    }
    if (!changed) { converged = 1; break; }
  }
  if (converged_out) *converged_out = converged;
  return 1;
}

static inline int air_cpu_coproc_liveness_and_interference(
    uint64_t (*interf)[4], const AirFunction *f,
    const AirAllocation *a, unsigned ncheck) {
  (void)a;
  if (!interf || !f || !f->nb || !ncheck || ncheck > 256u || f->nb > 512u) return 0;
  for (unsigned k = 0; k < f->nb; k++)
    if (f->block[k].exit == AIR_JMPI) return 0;
  unsigned nb = f->nb;
  uint64_t (*use)[4] = (uint64_t (*)[4])calloc(nb, sizeof *use);
  uint64_t (*def)[4] = (uint64_t (*)[4])calloc(nb, sizeof *def);
  uint64_t (*in)[4]  = (uint64_t (*)[4])calloc(nb, sizeof *in);
  uint64_t (*out)[4] = (uint64_t (*)[4])calloc(nb, sizeof *out);
  if (!use || !def || !in || !out) {
    free(use); free(def); free(in); free(out);
    return 0;
  }
  for (unsigned k = 0; k < nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_VGET && v->imm < ncheck) {
        unsigned s = (unsigned)v->imm;
        if (!(def[k][s >> 6] & (UINT64_C(1) << (s & 63u))))
          use[k][s >> 6] |= UINT64_C(1) << (s & 63u);
      } else if (v->op == AIR_VSET && v->imm < ncheck) {
        unsigned s = (unsigned)v->imm;
        def[k][s >> 6] |= UINT64_C(1) << (s & 63u);
      }
    }
  }
  int conv = 0;
  int ok = air_cpu_coproc_slot_live(f, 4u, nb + 4u, &use[0][0], &def[0][0],
                                    &in[0][0], &out[0][0], &conv);
  if (!ok || !conv) {
    free(use); free(def); free(in); free(out);
    return 0;
  }
  memset(interf, 0, (size_t)ncheck * sizeof *interf);
  for (unsigned k = 0; k < nb; k++) {
    uint64_t live[4] = { out[k][0], out[k][1], out[k][2], out[k][3] };
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->end; i-- > b->start;) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_VSET && v->imm < ncheck) {
        unsigned s = (unsigned)v->imm;
        air_cpu_simd_or4(interf[s], live);
        live[s >> 6] &= ~(UINT64_C(1) << (s & 63u));
      } else if (v->op == AIR_VGET && v->imm < ncheck) {
        unsigned s = (unsigned)v->imm;
        live[s >> 6] |= UINT64_C(1) << (s & 63u);
      }
    }
    /* Entry-live mutual interference across live-in set. */
    for (unsigned w = 0; w < 4u; w++) {
      uint64_t bits = live[w];
      while (bits) {
        unsigned bit = (unsigned)__builtin_ctzll(bits);
        unsigned s = (w << 6) | bit;
        if (s < ncheck) air_cpu_simd_or4(interf[s], live);
        bits &= bits - 1u;
      }
    }
  }
  /* Symmetrize & clear diagonal. */
  for (unsigned s = 0; s < ncheck; s++) {
    interf[s][s >> 6] &= ~(UINT64_C(1) << (s & 63u));
    for (unsigned w = 0; w < 4u; w++) {
      uint64_t bits = interf[s][w];
      while (bits) {
        unsigned bit = (unsigned)__builtin_ctzll(bits);
        unsigned t = (w << 6) | bit;
        if (t < ncheck) interf[t][s >> 6] |= UINT64_C(1) << (s & 63u);
        bits &= bits - 1u;
      }
    }
  }
  free(use); free(def); free(in); free(out);
  return 1;
}

static inline int air_cpu_coproc_csr_fixpoint(unsigned nb, unsigned nw, unsigned max_passes,
                                              const uint32_t *csr_off, const uint32_t *csr_to,
                                              const uint64_t *gen, const uint64_t *kill,
                                              uint64_t *in, uint64_t *out, int *converged_out) {
  if (!nb || !nw || !csr_off || !gen || !kill || !in || !out) return 0;
  for (unsigned k = 0; k < nb; k++) {
    for (unsigned w = 0; w < nw; w++) {
      in[k * nw + w] = gen[k * nw + w];
      out[k * nw + w] = 0;
    }
  }
  int conv = 0;
  for (unsigned pass = 0; pass < max_passes; pass++) {
    int changed = 0;
    for (unsigned k = nb; k-- > 0;) {
      uint64_t *ok = out + k * nw;
      uint64_t *ik = in + k * nw;
      const uint64_t *gk = gen + k * nw;
      const uint64_t *kk = kill + k * nw;
      for (unsigned e = csr_off[k]; e < csr_off[k + 1u]; e++) {
        unsigned t = csr_to[e];
        if (t >= nb) continue;
        const uint64_t *it = in + t * nw;
        unsigned w = 0;
        for (; w + 4u <= nw; w += 4u) air_cpu_simd_or4(ok + w, it + w);
        for (; w < nw; w++) ok[w] |= it[w];
      }
      for (unsigned w = 0; w < nw; w++) {
        uint64_t ni = gk[w] | (ok[w] & ~kk[w]);
        if (ni != ik[w]) { ik[w] = ni; changed = 1; }
      }
    }
    if (!changed) { conv = 1; break; }
  }
  if (converged_out) *converged_out = conv;
  return 1;
}

static inline int air_cpu_coproc_batch_liveness_and_interference(
    unsigned bcnt, uint64_t (**interfs)[4],
    const AirFunction *const *fns,
    const AirAllocation *const *allocs,
    const unsigned *nchecks) {
  if (!bcnt || !interfs || !fns || !nchecks || !interfs[0]) return 0;
  for (unsigned i = 0; i < bcnt; i++) {
    if (!air_cpu_coproc_liveness_and_interference(
            interfs[i], fns[i], allocs ? allocs[i] : NULL, nchecks[i]))
      return 0;
  }
  return 1;
}
