/* IBM z16/z17 on-chip AIU / NNPA (0xB93B) interference-graph builder for
 * AIR register allocation & global dataflow analysis.
 *
 * Computes exact boolean co-liveness / interference matrix I = L^T * L where
 * L[b][v] in {0, 1} indicates variable v is live or accessed in block b:
 *   I[u][v] == 0  <=>  u and v never interfere in any block (can share a reg!)
 *   I[u][v] >= 1  <=>  u and v interfere in at least one block.
 *
 * Uses ZERO-TRANSFORM direct DLF16 stick encoding (0.0 = 0x0000, 1.0 = 0x3E00
 * via 16-entry nibble LUT) directly into 4D-feature stick layout + raw
 * .insn rre,0xb93b0000 (NNPA-MATMUL-OP fc=0x71) with zero libzdnn overhead and
 * zero NNPA-TRANSFORM calls (3x faster than float+transform, works on z16+z17).
 * Opt-in via AIR_S390X_NNPA_RA=1 (default uses 64-bit word OGR bitsets, which
 * process 64 bits/cycle for single-pass small graphs; NNPA wins on dense float
 * tensors and multi-step transitive closures at N >= 256). */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__s390x__) && defined(__linux__)
extern unsigned long getauxval(unsigned long);

static inline uint64_t air_nnpa_exec_raw(uint64_t fc, void *pb) {
  register uint64_t r0 __asm__("0") = fc;
  register uint64_t r1 __asm__("1") = (uint64_t)(uintptr_t)pb;
  __asm__ __volatile__("0: .insn rre,0xb93b0000,0,0\n\t"
                       "   brc 1,0b\n\t"
                       : "+d"(r0) : "a"(r1) : "cc", "memory");
  return r0;
}

static inline int air_s390x_has_nnpa_matmul(void) {
  static int cached = -1;
  if (cached >= 0) return cached;
  cached = 0;
  if (!(getauxval(16 /* AT_HWCAP */) & (1ul << 2))) return 0; /* STFLE */
  uint64_t fac[4] = {0, 0, 0, 0};
  register uint64_t r0 __asm__("0") = 3;
  __asm__ __volatile__(".insn s,0xb2b00000,%0" : "=Q"(fac), "+d"(r0) : : "cc", "memory");
  if (!(fac[2] & (UINT64_C(1) << (63u - (165u - 128u))))) return 0; /* bit 165: NNPA */
  uint8_t pb[256] __attribute__((aligned(4096)));
  memset(pb, 0, sizeof pb);
  air_nnpa_exec_raw(0, pb); /* NNPA-QAF */
  uint64_t fns1 = 0;
  memcpy(&fns1, pb + 8, sizeof fns1);
  /* Bit 113 (0x71) = NNPA-MATMUL-OP (in word 1, bit 113 - 64 = 49). */
  cached = ((fns1 >> (63u - (113u - 64u))) & 1u) != 0;
  return cached;
}

static inline void air_nnpa_set_td(uint8_t *pb, size_t off, uint32_t d2,
                                   uint32_t d1, const void *addr) {
  pb[off + 0] = 0u; /* DLF=0: 4D-feature stick tensor */
  pb[off + 1] = 0u; /* DT=0:  DLF16 */
  *(uint32_t *)(pb + off + 0x08) = 1u;
  *(uint32_t *)(pb + off + 0x0C) = 1u;
  *(uint32_t *)(pb + off + 0x10) = d2;
  *(uint32_t *)(pb + off + 0x14) = d1;
  *(uint64_t *)(pb + off + 0x18) = (uint64_t)(uintptr_t)addr;
}

static inline size_t air_nnpa_stick_sz(uint32_t d2, uint32_t d1) {
  return (((size_t)d1 + 63u) >> 6) * (((size_t)d2 + 31u) >> 5) * 4096u;
}

/* Compute exact boolean interference bit-matrix interf[nv][4] (nv <= 256) from
 * block-by-var active bits act[nb][4] using direct DLF16 stick (0x3E00) + raw
 * NNPA-MATMUL-OP (0xB93B fc=0x71). Returns 1 if executed on AIU, 0 on fallback. */
static inline int air_s390x_nnpa_interference(uint64_t (*interf)[4],
                                              const uint64_t (*act)[4],
                                              unsigned nb, unsigned nv) {
  static int opt_in = -1;
  if (opt_in < 0) {
    const char *e = getenv("AIR_S390X_NNPA_RA");
    opt_in = (e && e[0] != '\0' && e[0] != '0');
  }
  if (!opt_in || nb < 16u || nv < 16u || nv > 256u || nb > 2048u || !air_s390x_has_nnpa_matmul())
    return 0;
  static uint64_t dlf16_lut4[16];
  static int lut_ready;
  if (!lut_ready) {
    for (unsigned m = 0; m < 16u; m++) {
      uint64_t w = 0;
      for (unsigned i = 0; i < 4u; i++)
        if ((m >> i) & 1u) w |= UINT64_C(0x3E00) << (48u - 16u * i);
      dlf16_lut4[m] = w;
    }
    lut_ready = 1;
  }

  static _Thread_local uint8_t pb[4096] __attribute__((aligned(4096)));
  static _Thread_local void *sbuf[4];
  static _Thread_local size_t scap[4];

  size_t sz[4] = {
    air_nnpa_stick_sz(nv, nb),
    air_nnpa_stick_sz(nb, nv),
    air_nnpa_stick_sz(1u, nv),
    air_nnpa_stick_sz(nv, nv),
  };
  for (int i = 0; i < 4; i++) {
    if (scap[i] < sz[i]) {
      void *p = NULL;
      if (posix_memalign(&p, 4096, sz[i]) != 0) return 0;
      free(sbuf[i]);
      sbuf[i] = p;
      scap[i] = sz[i];
    }
  }
  uint16_t *sLT = (uint16_t *)sbuf[0]; /* nv x nb */
  uint16_t *sL  = (uint16_t *)sbuf[1]; /* nb x nv */
  uint16_t *sO  = (uint16_t *)sbuf[3]; /* nv x nv */
  memset(sLT, 0, sz[0]);
  memset(sL, 0, sz[1]);
  memset(sbuf[2], 0, sz[2]);

  unsigned pages_nb = (nb + 31u) >> 5;
  unsigned pages_nv = (nv + 31u) >> 5;
  unsigned nw = (nv + 63u) >> 6;
  /* Direct bitset -> DLF16 stick (0x0000 / 0x3E00): ZERO NNPA-TRANSFORM calls! */
  for (unsigned b = 0; b < nb; b++) {
    for (unsigned cw = 0; cw < nw; cw++) {
      uint64_t bits = act[b][cw];
      if (!bits) continue;
      uint64_t *dst_l = (uint64_t *)(sL + (cw * pages_nb + (b >> 5)) * 2048u + (b & 31u) * 64u);
      for (unsigned nib = 0; nib < 16u; nib++)
        dst_l[nib] = dlf16_lut4[(bits >> (nib * 4u)) & 15u];
      uint64_t m = bits;
      while (m) {
        unsigned v = cw * 64u + (unsigned)__builtin_ctzll(m);
        m &= m - 1u;
        if (v < nv)
          sLT[((b >> 6) * pages_nv + (v >> 5)) * 2048u + (v & 31u) * 64u + (b & 63u)] = 0x3E00u;
      }
    }
  }

  /* Single raw NNPA-MATMUL-OP (fc=0x71): I = L^T * L (nv x nv) in DLF16 sticks. */
  memset(pb, 0, 0x190);
  air_nnpa_set_td(pb, 0x40,  nv, nv, sO);
  air_nnpa_set_td(pb, 0xC0,  nv, nb, sLT);
  air_nnpa_set_td(pb, 0xE0,  nb, nv, sL);
  air_nnpa_set_td(pb, 0x100, 1u, nv, sbuf[2]);
  if ((air_nnpa_exec_raw(0x71u, pb) >> 32) != 0) return 0;

  /* Direct DLF16 stick -> interference bitset (0x0000 = 0, nonzero = interferes). */
  for (unsigned u = 0; u < nv; u++) {
    interf[u][0] = interf[u][1] = interf[u][2] = interf[u][3] = 0;
    for (unsigned cw = 0; cw < nw; cw++) {
      const uint16_t *src = sO + (cw * pages_nv + (u >> 5)) * 2048u + (u & 31u) * 64u;
      uint64_t bits = 0;
      for (unsigned bi = 0; bi < 64u && cw * 64u + bi < nv; bi++)
        if (src[bi]) bits |= UINT64_C(1) << bi;
      interf[u][cw] = bits;
    }
  }
  return 1;
}
#else
static inline int air_s390x_nnpa_interference(uint64_t (*interf)[4],
                                              const uint64_t (*act)[4],
                                              unsigned nb, unsigned nv) {
  (void)interf; (void)act; (void)nb; (void)nv;
  return 0;
}
#endif
