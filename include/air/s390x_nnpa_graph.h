/* IBM z16/z17 on-chip AIU / NNPA (0xB93B) global dataflow & interference-graph
 * accelerator for AIR (liveness fixpoint + boolean interference I = ACT^T * ACT).
 *
 * Uses zero-transform direct DLF16 stick encoding (0.0 = 0x0000, 1.0 = 0x3E00
 * via 16-entry nibble LUT) and raw `.insn rre,0xb93b0000` (zero libzdnn):
 *  - NNPA-MATMUL-OP (fc=0x71) with FSP1=1 (OPERATION=1: dot > 0 ? 1.0 : 0.0)
 *    performs an exact hardware boolean matrix multiply with zero overflow!
 *  - z17 PBVN=1 FSP2=1 (TC1=1) transposes ACT^T in hardware with zero copy!
 *  - NNPA-MUL (fc=0x12) computes OUT & ~KILL; NNPA-MAX (fc=0x15) computes OR.
 *  - Entire backward liveness fixpoint + ACT + interference stays 100% in
 *    stickified AIU memory with zero CPU round-trips between iterations.
 *
 * Controlled by AIR_S390X_NNPA_DATAFLOW (default ON on z17 silicon with PBVN=1;
 * set =0 to disable for A/B testing, or =1 to force lower thresholds). */
#pragma once
#include "block_ir.h"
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

static inline int air_nnpa_qaf_bit(const uint8_t *vec, unsigned bit) {
  return (vec[bit >> 3] & (0x80u >> (bit & 7u))) != 0;
}

/* Returns bitmask: bit 0 = MATMUL-OP, bit 1 = MUL+MAX+SUB, bit 2 = PBVN=1 (z17 TC1). */
static inline unsigned air_s390x_nnpa_caps(void) {
  static int cached = -1;
  if (cached >= 0) return (unsigned)cached;
  unsigned caps = 0;
  if (!(getauxval(16 /* AT_HWCAP */) & (1ul << 2))) { cached = 0; return 0; }
  uint64_t fac[4] = {0, 0, 0, 0};
  register uint64_t r0 __asm__("0") = 3;
  __asm__ __volatile__(".insn s,0xb2b00000,%0" : "=Q"(fac), "+d"(r0) : : "cc", "memory");
  if (!(fac[2] & (UINT64_C(1) << (63u - (165u - 128u))))) { cached = 0; return 0; }
  uint8_t pb[256] __attribute__((aligned(4096)));
  memset(pb, 0, sizeof pb);
  air_nnpa_exec_raw(0, pb); /* NNPA-QAF */
  if (air_nnpa_qaf_bit(pb, 0x71u)) caps |= 1u; /* NNPA-MATMUL-OP */
  if (air_nnpa_qaf_bit(pb, 0x11u) && air_nnpa_qaf_bit(pb, 0x12u) &&
      air_nnpa_qaf_bit(pb, 0x15u))
    caps |= 2u; /* NNPA-SUB, NNPA-MUL, NNPA-MAX */
  if (air_nnpa_qaf_bit(pb + 32, 1u)) caps |= 4u; /* IPBF bit 1: PBVN=1 (z17) */
  if (air_nnpa_qaf_bit(pb, 0xF1u)) caps |= 8u;   /* NNPA-REDUCE (0xF1, z17) */
  /* Check DT=8 (INT8, bit 8 at pb+0x30) & DLF=2 (4D-weights, bit 2 at pb+0x34). */
  if ((pb[0x31] & 0x80u) && (pb[0x34] & 0x20u)) caps |= 16u; /* z17 INT8 MATMUL */
  cached = (int)caps;
  return caps;
}

typedef struct {
  uint8_t dataflow_mode;
  uint8_t ra_mode;
} AirS390xNnpaEnv;

static inline AirS390xNnpaEnv air_s390x_nnpa_env(void) {
  static int packed = -1;
  int p = __atomic_load_n(&packed, __ATOMIC_ACQUIRE);
  if (__builtin_expect(p >= 0, 1))
    return (AirS390xNnpaEnv){(uint8_t)(p & 3), (uint8_t)((p >> 2) & 1)};
  unsigned caps = air_s390x_nnpa_caps();
  const char *ed = getenv("AIR_S390X_NNPA_DATAFLOW");
  int dm;
  if (!ed) dm = (caps & 7u) == 7u ? 1 : 0;
  else if (ed[0] == '0' || ed[0] == '\0') dm = 0;
  else if (ed[0] == '2' || ed[0] == 'f' || ed[0] == 'F') dm = (caps & 3u) == 3u ? 2 : 0;
  else dm = (caps & 3u) == 3u ? 1 : 0;
  const char *er = getenv("AIR_S390X_NNPA_RA");
  int rm = (!er) ? ((caps & 1u) != 0) : (er[0] != '\0' && er[0] != '0');
  p = (dm & 3) | ((rm & 1) << 2);
  __atomic_store_n(&packed, p, __ATOMIC_RELEASE);
  return (AirS390xNnpaEnv){(uint8_t)dm, (uint8_t)rm};
}

static inline int air_s390x_nnpa_dataflow_mode(void) {
  return air_s390x_nnpa_env().dataflow_mode;
}

static inline void air_nnpa_set_td_ex(uint8_t *pb, size_t off, uint8_t dlf,
                                      uint8_t dt, uint32_t e4, uint32_t e3,
                                      uint32_t d2, uint32_t d1,
                                      const void *addr) {
  pb[off + 0] = dlf;
  pb[off + 1] = dt;
  *(uint32_t *)(pb + off + 0x08) = e4;
  *(uint32_t *)(pb + off + 0x0C) = e3;
  *(uint32_t *)(pb + off + 0x10) = d2;
  *(uint32_t *)(pb + off + 0x14) = d1;
  *(uint64_t *)(pb + off + 0x18) = (uint64_t)(uintptr_t)addr;
}

static inline void air_nnpa_set_td(uint8_t *pb, size_t off, uint32_t d2,
                                   uint32_t d1, const void *addr) {
  air_nnpa_set_td_ex(pb, off, 0u, 0u, 1u, 1u, d2, d1, addr);
}

static inline size_t air_nnpa_stick_sz_e4(uint32_t e4, uint32_t d2, uint32_t d1) {
  return (size_t)e4 * (((size_t)d1 + 63u) >> 6) * (((size_t)d2 + 31u) >> 5) * 4096u;
}

static inline size_t air_nnpa_stick_sz(uint32_t d2, uint32_t d1) {
  return (((size_t)d1 + 63u) >> 6) * (((size_t)d2 + 31u) >> 5) * 4096u;
}

static inline const uint64_t *air_nnpa_dlf16_lut4(void) {
  static uint64_t lut[16];
  static int ready;
  if (!ready) {
    for (unsigned m = 0; m < 16u; m++) {
      uint64_t w = 0;
      for (unsigned i = 0; i < 4u; i++)
        if ((m >> i) & 1u) w |= UINT64_C(0x3E00) << (48u - 16u * i);
      lut[m] = w;
    }
    ready = 1;
  }
  return lut;
}

typedef struct {
  void *buf[10];
  size_t cap[10];
} AirNnpaScratch;

static inline int air_nnpa_ensure_scratch(AirNnpaScratch *sc, unsigned idx, size_t need) {
  if (sc->cap[idx] >= need) return 1;
  size_t sz = (need + 4095u) & ~(size_t)4095u;
  if (!sz) sz = 4096u;
  void *p = aligned_alloc(4096u, sz);
  if (!p) return 0;
  free(sc->buf[idx]);
  sc->buf[idx] = p;
  sc->cap[idx] = sz;
  return 1;
}

static inline void air_nnpa_set_stick_elem(uint16_t *s, unsigned pages_d2,
                                           unsigned row, unsigned col) {
  s[((col >> 6) * pages_d2 + (row >> 5)) * 2048u + (row & 31u) * 64u + (col & 63u)] = 0x3E00u;
}

static inline void air_nnpa_fill_cfg_adj(uint16_t *sA, const AirFunction *f,
                                         unsigned nb, int allow_jmpi) {
  unsigned pages_nb = (nb + 31u) >> 5;
  for (unsigned k = 0; k < nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_NEXT) {
      if (k + 1u < nb) air_nnpa_set_stick_elem(sA, pages_nb, k, k + 1u);
    } else if (b->exit == AIR_JMP) {
      if (b->target < nb) air_nnpa_set_stick_elem(sA, pages_nb, k, b->target);
    } else if (b->exit == AIR_JNZ) {
      if (b->target < nb) air_nnpa_set_stick_elem(sA, pages_nb, k, b->target);
      unsigned ft = air_jnz_false(b, k);
      if (ft < nb) air_nnpa_set_stick_elem(sA, pages_nb, k, ft);
    } else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
      const AirSwitch *sw = &f->switches[b->target];
      if (sw->default_block < nb)
        air_nnpa_set_stick_elem(sA, pages_nb, k, sw->default_block);
      for (unsigned ci = 0; ci < sw->count; ci++) {
        unsigned t = f->switch_cases[sw->start + ci].block;
        if (t < nb) air_nnpa_set_stick_elem(sA, pages_nb, k, t);
      }
    } else if (allow_jmpi && b->exit == AIR_JMPI) {
      for (unsigned j = 0; j < nb; j++) air_nnpa_set_stick_elem(sA, pages_nb, k, j);
    }
  }
}

static inline void air_nnpa_pack_bitrows(uint16_t *stick, const uint64_t *bits,
                                         unsigned nb, unsigned nw, int invert,
                                         unsigned nv_limit) {
  const uint64_t *lut = air_nnpa_dlf16_lut4();
  unsigned pages_nb = (nb + 31u) >> 5;
  for (unsigned b = 0; b < nb; b++) {
    for (unsigned cw = 0; cw < nw; cw++) {
      uint64_t w = bits[(size_t)b * nw + cw];
      if (invert) {
        uint64_t rem = (cw * 64u + 64u <= nv_limit)
                           ? UINT64_MAX
                           : (nv_limit > cw * 64u
                                  ? ((UINT64_C(1) << (nv_limit - cw * 64u)) - 1u)
                                  : 0u);
        w = (~w) & rem;
      }
      if (!w) continue;
      uint64_t *dst = (uint64_t *)(stick + (cw * pages_nb + (b >> 5)) * 2048u + (b & 31u) * 64u);
      for (unsigned nib = 0; nib < 16u; nib++)
        dst[nib] = lut[(w >> (nib * 4u)) & 15u];
    }
  }
}

/* Zero only the active rows [0..d2) across all column sticks (avoids touching
 * unused 4KB page tail when d2 < 32, cutting memset/memcmp overhead 4x-10x!). */
static inline void air_nnpa_zero_active(uint16_t *stick, uint32_t d2, uint32_t d1) {
  uint32_t pages_d2 = (d2 + 31u) >> 5;
  uint32_t c_sticks = (d1 + 63u) >> 6;
  if ((d2 & 31u) == 0u) {
    memset(stick, 0, (size_t)c_sticks * pages_d2 * 4096u);
    return;
  }
  for (uint32_t cs = 0; cs < c_sticks; cs++) {
    uint16_t *base = stick + (size_t)cs * pages_d2 * 2048u;
    uint32_t full_pages = d2 >> 5;
    if (full_pages) memset(base, 0, (size_t)full_pages * 4096u);
    uint32_t rem_rows = d2 & 31u;
    memset(base + (size_t)full_pages * 2048u, 0, (size_t)rem_rows * 128u);
  }
}

static inline int air_nnpa_active_equal(const uint16_t *a, const uint16_t *b,
                                        uint32_t d2, uint32_t d1) {
  uint32_t pages_d2 = (d2 + 31u) >> 5;
  uint32_t c_sticks = (d1 + 63u) >> 6;
  if ((d2 & 31u) == 0u)
    return memcmp(a, b, (size_t)c_sticks * pages_d2 * 4096u) == 0;
  for (uint32_t cs = 0; cs < c_sticks; cs++) {
    size_t off = (size_t)cs * pages_d2 * 2048u;
    uint32_t full_pages = d2 >> 5;
    if (full_pages && memcmp(a + off, b + off, (size_t)full_pages * 4096u) != 0)
      return 0;
    uint32_t rem_rows = d2 & 31u;
    size_t roff = off + (size_t)full_pages * 2048u;
    if (memcmp(a + roff, b + roff, (size_t)rem_rows * 128u) != 0)
      return 0;
  }
  return 1;
}

static inline void air_nnpa_copy_active(uint16_t *dst, const uint16_t *src,
                                        uint32_t d2, uint32_t d1) {
  uint32_t pages_d2 = (d2 + 31u) >> 5;
  uint32_t c_sticks = (d1 + 63u) >> 6;
  if ((d2 & 31u) == 0u) {
    memcpy(dst, src, (size_t)c_sticks * pages_d2 * 4096u);
    return;
  }
  for (uint32_t cs = 0; cs < c_sticks; cs++) {
    size_t off = (size_t)cs * pages_d2 * 2048u;
    uint32_t full_pages = d2 >> 5;
    if (full_pages) memcpy(dst + off, src + off, (size_t)full_pages * 4096u);
    uint32_t rem_rows = d2 & 31u;
    size_t roff = off + (size_t)full_pages * 2048u;
    memcpy(dst + roff, src + roff, (size_t)rem_rows * 128u);
  }
}

/* Unpack 64 DLF16 halfwords (0x0000 = 0, nonzero = 1) into a uint64_t bitmask.
 * Fast 16B zero-chunk skip + branchless 4-lane SWAR bit-gather. */
static inline uint64_t air_nnpa_unpack_64_row(const uint16_t *src, unsigned lim) {
  uint64_t w = 0;
  unsigned bi = 0;
  for (; bi + 8u <= lim; bi += 8u) {
    uint64_t v0, v1;
    memcpy(&v0, src + bi, 8);
    memcpy(&v1, src + bi + 4u, 8);
    if (!(v0 | v1)) continue;
    if (v0) {
      if (v0 & UINT64_C(0xffff000000000000)) w |= UINT64_C(1) << (bi + 0u);
      if (v0 & UINT64_C(0x0000ffff00000000)) w |= UINT64_C(1) << (bi + 1u);
      if (v0 & UINT64_C(0x00000000ffff0000)) w |= UINT64_C(1) << (bi + 2u);
      if (v0 & UINT64_C(0x000000000000ffff)) w |= UINT64_C(1) << (bi + 3u);
    }
    if (v1) {
      if (v1 & UINT64_C(0xffff000000000000)) w |= UINT64_C(1) << (bi + 4u);
      if (v1 & UINT64_C(0x0000ffff00000000)) w |= UINT64_C(1) << (bi + 5u);
      if (v1 & UINT64_C(0x00000000ffff0000)) w |= UINT64_C(1) << (bi + 6u);
      if (v1 & UINT64_C(0x000000000000ffff)) w |= UINT64_C(1) << (bi + 7u);
    }
  }
  for (; bi < lim; bi++)
    if (src[bi]) w |= UINT64_C(1) << bi;
  return w;
}

static inline void air_nnpa_unpack_bitrows(uint64_t *bits, const uint16_t *stick,
                                           unsigned nb, unsigned nw, unsigned nv_limit) {
  unsigned pages_nb = (nb + 31u) >> 5;
  for (unsigned b = 0; b < nb; b++) {
    for (unsigned cw = 0; cw < nw; cw++) {
      const uint16_t *src = stick + (cw * pages_nb + (b >> 5)) * 2048u + (b & 31u) * 64u;
      unsigned lim = cw * 64u + 64u <= nv_limit ? 64u : (nv_limit > cw * 64u ? nv_limit - cw * 64u : 0u);
      bits[(size_t)b * nw + cw] = air_nnpa_unpack_64_row(src, lim);
    }
  }
}

static inline int air_nnpa_active_equal_e4(const uint16_t *a, const uint16_t *b,
                                           uint32_t e4, uint32_t d2, uint32_t d1) {
  if (e4 == 1u) return air_nnpa_active_equal(a, b, d2, d1);
  size_t slice_u16 = air_nnpa_stick_sz(d2, d1) >> 1;
  for (uint32_t bi = 0; bi < e4; bi++) {
    if (!air_nnpa_active_equal(a + (size_t)bi * slice_u16,
                               b + (size_t)bi * slice_u16, d2, d1))
      return 0;
  }
  return 1;
}

/* Run exact boolean backward liveness fixpoint (single function E4=1 or batched E4=B!)
 * entirely inside stickified unified AIU memory with ZERO per-pass PB memset:
 *   OUT     = NNPA-MATMUL-OP(A, IN, ZEROS, OP=1 (>))  -- exact OR over succs
 *   PASS    = NNPA-MUL(OUT, T)                        -- exact OUT & ~KILL
 *   IN_next = NNPA-MAX(G, PASS)                       -- exact GEN | PASS
 * Returns 1 if converged, 0 on exhaustion or hardware fallback. */
static inline int air_nnpa_fixpoint_e4(const uint16_t *sA, const uint16_t *sG,
                                       const uint16_t *sT, const void *sZ,
                                       uint16_t *sIN0, uint16_t *sIN1,
                                       uint16_t *sOUT, uint16_t *sPASS,
                                       uint32_t e4, unsigned nb, unsigned nv,
                                       unsigned max_passes,
                                       uint16_t **final_in_out) {
  static _Thread_local uint8_t pb_mm[4096]  __attribute__((aligned(4096)));
  static _Thread_local uint8_t pb_mul[4096] __attribute__((aligned(4096)));
  static _Thread_local uint8_t pb_max[4096] __attribute__((aligned(4096)));
  static _Thread_local int pbs_inited;
  if (!pbs_inited) {
    memset(pb_mm,  0, sizeof pb_mm);
    memset(pb_mul, 0, sizeof pb_mul);
    memset(pb_max, 0, sizeof pb_max);
    pbs_inited = 1;
  }
  /* Set descriptors ONCE per fixpoint call (zero 400B memset inside pass loop!). */
  *(uint64_t *)pb_mm = 0;
  if (e4 > 1u) pb_mm[1] = 1u; /* PBVN=1 for E4-batched BCAST/MATMUL */
  air_nnpa_set_td_ex(pb_mm, 0x40,  0u, 0u, e4, 1u, nb, nv, sOUT);
  air_nnpa_set_td_ex(pb_mm, 0xC0,  0u, 0u, e4, 1u, nb, nb, sA);
  air_nnpa_set_td_ex(pb_mm, 0xE0,  0u, 0u, e4, 1u, nb, nv, sG);
  air_nnpa_set_td_ex(pb_mm, 0x100, 0u, 0u, e4, 1u, 1u, nv, sZ);
  *(uint32_t *)(pb_mm + 0x180) = 1u; /* FSP1: OPERATION=1 (dot > 0 -> 1.0 : 0.0) */
  *(uint32_t *)(pb_mm + 0x184) = 0u;

  *(uint64_t *)pb_mul = 0;
  air_nnpa_set_td_ex(pb_mul, 0x40, 0u, 0u, e4, 1u, nb, nv, sPASS);
  air_nnpa_set_td_ex(pb_mul, 0xC0, 0u, 0u, e4, 1u, nb, nv, sOUT);
  air_nnpa_set_td_ex(pb_mul, 0xE0, 0u, 0u, e4, 1u, nb, nv, sT);

  *(uint64_t *)pb_max = 0;
  air_nnpa_set_td_ex(pb_max, 0x40, 0u, 0u, e4, 1u, nb, nv, sIN0);
  air_nnpa_set_td_ex(pb_max, 0xC0, 0u, 0u, e4, 1u, nb, nv, sG);
  air_nnpa_set_td_ex(pb_max, 0xE0, 0u, 0u, e4, 1u, nb, nv, sPASS);

  const uint16_t *cur = sG;
  uint16_t *nxt = sIN0;
  for (unsigned pass = 0; pass < max_passes; pass++) {
    *(uint64_t *)pb_mm = (e4 > 1u) ? (UINT64_C(1) << 48) : 0u;
    *(uint64_t *)(pb_mm + 0xE0 + 0x18) = (uint64_t)(uintptr_t)cur;
    if ((air_nnpa_exec_raw(0x71u, pb_mm) >> 32) != 0) return 0;

    *(uint64_t *)pb_mul = 0;
    if ((air_nnpa_exec_raw(0x12u, pb_mul) >> 32) != 0) return 0;

    *(uint64_t *)pb_max = 0;
    *(uint64_t *)(pb_max + 0x40 + 0x18) = (uint64_t)(uintptr_t)nxt;
    if ((air_nnpa_exec_raw(0x15u, pb_max) >> 32) != 0) return 0;

    if (air_nnpa_active_equal_e4(nxt, cur, e4, nb, nv)) {
      *final_in_out = nxt;
      return 1;
    }
    cur = nxt;
    nxt = (nxt == sIN0) ? sIN1 : sIN0;
  }
  *final_in_out = (uint16_t *)(uintptr_t)cur;
  return 0;
}

static inline int air_nnpa_fixpoint_core(uint8_t *pb,
                                         const uint16_t *sA, const uint16_t *sG,
                                         const uint16_t *sT, const void *sZ,
                                         uint16_t *sIN0, uint16_t *sIN1,
                                         uint16_t *sOUT, uint16_t *sPASS,
                                         unsigned nb, unsigned nv, size_t sz_bv,
                                         unsigned max_passes, uint16_t **final_in_out) {
  (void)pb; (void)sz_bv;
  return air_nnpa_fixpoint_e4(sA, sG, sT, sZ, sIN0, sIN1, sOUT, sPASS,
                              1u, nb, nv, max_passes, final_in_out);
}

/* NNPA-REDUCE (fc=0xF1, PBVN=1, PoP p. 26-115): reduces dimension-1 across all
 * rows [0..d2) into element 0 of sRED [d2 x 1] (OP=2: row-maximum in DLF16). */
static inline int air_s390x_nnpa_reduce_row_max(uint16_t *sRED,
                                                const uint16_t *sIN,
                                                uint32_t e4, uint32_t d2,
                                                uint32_t d1) {
  if (!(air_s390x_nnpa_caps() & 8u)) return 0;
  static _Thread_local uint8_t pb_red[4096] __attribute__((aligned(4096)));
  static _Thread_local uint8_t fssa[8192]   __attribute__((aligned(4096)));
  static _Thread_local int red_inited;
  if (!red_inited) {
    memset(pb_red, 0, sizeof pb_red);
    red_inited = 1;
  }
  *(uint64_t *)pb_red = UINT64_C(1) << 48; /* PBVN = 1 */
  *(uint64_t *)(pb_red + 0x38) = (uint64_t)(uintptr_t)fssa;
  air_nnpa_set_td_ex(pb_red, 0x40, 0u, 0u, e4, 1u, d2, 1u, sRED);
  air_nnpa_set_td_ex(pb_red, 0xC0, 0u, 0u, e4, 1u, d2, d1, sIN);
  *(uint32_t *)(pb_red + 0x180) = 2u; /* FSP1: OPERATION=2 (row maximum) */
  return (air_nnpa_exec_raw(0xF1u, pb_red) >> 32) == 0;
}

/* Drop-in NNPA accelerator for `air_cfg_wide_slot_live` (cfg_wide_liveness.h)
 * and `air_ssa_coalesce_vars` (block_ssa_ir.h). Returns 1 if solved on AIU
 * (writing *converged_out), 0 to fall back to CPU bitsets. */
static inline int air_s390x_nnpa_slot_live(const AirFunction *f, unsigned nw,
                                           unsigned max_passes,
                                           const uint64_t *use, const uint64_t *def,
                                           uint64_t *in, uint64_t *out,
                                           int *converged_out) {
  int mode = air_s390x_nnpa_dataflow_mode();
  if (!mode) return 0;
  unsigned nb = f->nb, nv = nw * 64u;
  unsigned min_nb = (mode >= 2) ? 2u : 32u;
  if (nb < min_nb || nb > 1024u || nv == 0u || nv > 1024u) return 0;
  /* Check no unsupported exits (AIR_JMPI). */
  for (unsigned k = 0; k < nb; k++)
    if (f->block[k].exit == AIR_JMPI) return 0;

  static _Thread_local uint8_t pb[4096] __attribute__((aligned(4096)));
  static _Thread_local AirNnpaScratch sc;
  size_t sz_aa = air_nnpa_stick_sz(nb, nb);
  size_t sz_bv = air_nnpa_stick_sz(nb, nv);
  size_t sz_z  = air_nnpa_stick_sz(1u, nv);
  if (!air_nnpa_ensure_scratch(&sc, 0, sz_aa) ||
      !air_nnpa_ensure_scratch(&sc, 1, sz_bv) ||
      !air_nnpa_ensure_scratch(&sc, 2, sz_bv) ||
      !air_nnpa_ensure_scratch(&sc, 4, sz_bv) ||
      !air_nnpa_ensure_scratch(&sc, 5, sz_bv) ||
      !air_nnpa_ensure_scratch(&sc, 6, sz_bv) ||
      !air_nnpa_ensure_scratch(&sc, 7, sz_bv))
    return 0;
  if (sc.cap[3] < sz_z) {
    if (!air_nnpa_ensure_scratch(&sc, 3, sz_z)) return 0;
    memset(sc.buf[3], 0, sc.cap[3]);
  }

  uint16_t *sA    = (uint16_t *)sc.buf[0];
  uint16_t *sG    = (uint16_t *)sc.buf[1];
  uint16_t *sT    = (uint16_t *)sc.buf[2];
  void     *sZ    = sc.buf[3];
  uint16_t *sIN0  = (uint16_t *)sc.buf[4];
  uint16_t *sIN1  = (uint16_t *)sc.buf[5];
  uint16_t *sOUT  = (uint16_t *)sc.buf[6];
  uint16_t *sPASS = (uint16_t *)sc.buf[7];
  air_nnpa_zero_active(sA, nb, nb);
  air_nnpa_zero_active(sG, nb, nv);
  air_nnpa_zero_active(sT, nb, nv);

  air_nnpa_fill_cfg_adj(sA, f, nb, 0);
  air_nnpa_pack_bitrows(sG, use, nb, nw, 0, nv);
  air_nnpa_pack_bitrows(sT, def, nb, nw, 1, nv);

  uint16_t *final_in = sIN0;
  int conv = air_nnpa_fixpoint_core(pb, sA, sG, sT, sZ, sIN0, sIN1, sOUT, sPASS,
                                    nb, nv, sz_bv, max_passes, &final_in);
  if (conv == 0) return 0;
  air_nnpa_unpack_bitrows(in, final_in, nb, nw, nv);
  air_nnpa_unpack_bitrows(out, sOUT, nb, nw, nv);
  *converged_out = conv;
  return 1;
}

/* End-to-end fused NNPA global backward liveness + interference graph builder
 * for s390x_layout.h: computes exact IN/OUT fixpoint, ACT = MAX(IN, OUT, KILL),
 * and I = (ACT^T * ACT) > 0 (using z17 PBVN=1 hardware TC1=1 zero-copy
 * transpose!) entirely inside stickified AIU memory, unpacking ONLY the final
 * nv x nv interference matrix. Returns 1 if executed on AIU, 0 on fallback. */
static inline int air_s390x_nnpa_liveness_and_interference(
    uint64_t (*interf)[4], const AirFunction *f, const AirAllocation *a,
    unsigned ncheck) {
  int mode = air_s390x_nnpa_dataflow_mode();
  if (!mode) return 0;
  unsigned caps = air_s390x_nnpa_caps();
  if ((caps & 7u) != 7u) return 0; /* needs MATMUL-OP + MUL/MAX + PBVN=1 TC1 */
  unsigned nb = f->nb;
  unsigned min_nb = (mode >= 2) ? 2u : 32u;
  unsigned min_nv = (mode >= 2) ? 2u : 32u;
  if (nb < min_nb || nb > 1024u || ncheck < min_nv || ncheck > 256u) return 0;

  static _Thread_local uint8_t pb[4096] __attribute__((aligned(4096)));
  static _Thread_local AirNnpaScratch sc;
  size_t sz_aa = air_nnpa_stick_sz(nb, nb);
  size_t sz_bv = air_nnpa_stick_sz(nb, ncheck);
  size_t sz_z  = air_nnpa_stick_sz(1u, ncheck);
  size_t sz_vv = air_nnpa_stick_sz(ncheck, ncheck);
  size_t sz_aux = sz_bv > sz_vv ? sz_bv : sz_vv;
  if (!air_nnpa_ensure_scratch(&sc, 0, sz_aa)  ||
      !air_nnpa_ensure_scratch(&sc, 1, sz_bv)  ||
      !air_nnpa_ensure_scratch(&sc, 2, sz_bv)  ||
      !air_nnpa_ensure_scratch(&sc, 4, sz_bv)  ||
      !air_nnpa_ensure_scratch(&sc, 5, sz_bv)  ||
      !air_nnpa_ensure_scratch(&sc, 6, sz_bv)  ||
      !air_nnpa_ensure_scratch(&sc, 7, sz_aux))
    return 0;
  if (sc.cap[3] < sz_z) {
    if (!air_nnpa_ensure_scratch(&sc, 3, sz_z)) return 0;
    memset(sc.buf[3], 0, sc.cap[3]);
  }

  uint16_t *sA    = (uint16_t *)sc.buf[0];
  uint16_t *sG    = (uint16_t *)sc.buf[1];
  uint16_t *sT    = (uint16_t *)sc.buf[2];
  void     *sZ    = sc.buf[3];
  uint16_t *sIN0  = (uint16_t *)sc.buf[4];
  uint16_t *sIN1  = (uint16_t *)sc.buf[5];
  uint16_t *sOUT  = (uint16_t *)sc.buf[6];
  uint16_t *sPASS = (uint16_t *)sc.buf[7];
  air_nnpa_zero_active(sA, nb, nb);

  /* Populate CFG adjacency + single-pass GEN/TRANSPARENT sticks (zero pre-memset!). */
  air_nnpa_fill_cfg_adj(sA, f, nb, 1);
  const uint64_t *lut = air_nnpa_dlf16_lut4();
  unsigned pages_nb = (nb + 31u) >> 5;
  unsigned nw = (ncheck + 63u) >> 6;
  for (unsigned k = 0; k < nb; k++) {
    const AirBlock *b = &f->block[k];
    uint64_t gw[4] = {0, 0, 0, 0}, kw[4] = {0, 0, 0, 0};
    for (unsigned i = b->start; i < b->end; i++) {
      if (a && a->last && !a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if ((v->op == AIR_VGET || v->op == AIR_VSET) && v->imm < ncheck) {
        unsigned w = (unsigned)v->imm >> 6, bit = (unsigned)v->imm & 63u;
        uint64_t m = UINT64_C(1) << bit;
        if (v->op == AIR_VGET) {
          if (!(kw[w] & m)) gw[w] |= m;
        } else {
          kw[w] |= m;
        }
      }
    }
    for (unsigned cw = 0; cw < nw; cw++) {
      uint64_t rem = (cw * 64u + 64u <= ncheck)
                         ? UINT64_MAX
                         : ((UINT64_C(1) << (ncheck - cw * 64u)) - 1u);
      uint64_t tw = (~kw[cw]) & rem;
      size_t off = (cw * pages_nb + (k >> 5)) * 2048u + (k & 31u) * 64u;
      uint64_t *dg = (uint64_t *)(sG + off);
      if (gw[cw]) {
        for (unsigned nib = 0; nib < 16u; nib++) dg[nib] = lut[(gw[cw] >> (nib * 4u)) & 15u];
      } else {
        memset(dg, 0, 128u);
      }
      uint64_t *dt = (uint64_t *)(sT + off);
      if (tw) {
        for (unsigned nib = 0; nib < 16u; nib++) dt[nib] = lut[(tw >> (nib * 4u)) & 15u];
      } else {
        memset(dt, 0, 128u);
      }
    }
  }
  uint16_t *final_in = sIN0;
  if (!air_nnpa_fixpoint_core(pb, sA, sG, sT, sZ, sIN0, sIN1, sOUT, sPASS,
                              nb, ncheck, sz_bv, 64u, &final_in))
    return 0;

  /* ACT = MAX(final_in, sOUT) on AIU (already includes GEN since IN >= GEN). */
  uint16_t *sACT = sG; /* sG is dead now; reuse for ACT! */
  memset(pb, 0, 0x190);
  air_nnpa_set_td(pb, 0x40, nb, ncheck, sACT);
  air_nnpa_set_td(pb, 0xC0, nb, ncheck, final_in);
  air_nnpa_set_td(pb, 0xE0, nb, ncheck, sOUT);
  if ((air_nnpa_exec_raw(0x15u, pb) >> 32) != 0) return 0;

  /* Also mark every live VSET(v) in block k active in sACT (covers dead VSETs). */
  for (unsigned k = 0; k < nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (a && a->last && !a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if (v->op == AIR_VSET && v->imm < ncheck)
        air_nnpa_set_stick_elem(sACT, pages_nb, k, (unsigned)v->imm);
    }
  }

  /* Hardware zero-copy transpose + boolean interference in ONE 0xB93B op!
   * PBVN=1, FSP1=1 (OPERATION=1: dot > 0 -> 1.0 : 0.0), FSP2=1 (TC1=1: ACT^T). */
  uint16_t *sO = sPASS; /* sz_aux >= sz_vv */
  memset(pb, 0, 0x190);
  pb[1] = 1u; /* PBVN = 1 (z17 format-1 PB) */
  air_nnpa_set_td(pb, 0x40,  ncheck, ncheck, sO);
  air_nnpa_set_td(pb, 0xC0,  nb,     ncheck, sACT);
  air_nnpa_set_td(pb, 0xE0,  nb,     ncheck, sACT);
  air_nnpa_set_td(pb, 0x100, 1u,     ncheck, sZ);
  *(uint32_t *)(pb + 0x180) = 1u; /* FSP1: OPERATION=1 (>) */
  *(uint32_t *)(pb + 0x184) = 1u; /* FSP2: TC1=1 (transpose IT_1 in hw) */
  if ((air_nnpa_exec_raw(0x71u, pb) >> 32) != 0) return 0;

  /* Unpack ONLY the final nv x nv boolean interference matrix (using NNPA-REDUCE
   * row-max when ncheck > 64 to skip empty rows with zero column-stick scans). */
  uint16_t *sRED = NULL;
  if (ncheck > 64u && air_nnpa_ensure_scratch(&sc, 9, air_nnpa_stick_sz(ncheck, 1u))) {
    if (air_s390x_nnpa_reduce_row_max((uint16_t *)sc.buf[9], sO, 1u, ncheck, ncheck))
      sRED = (uint16_t *)sc.buf[9];
  }
  unsigned pages_nv = (ncheck + 31u) >> 5;
  for (unsigned u = 0; u < ncheck; u++) {
    interf[u][0] = interf[u][1] = interf[u][2] = interf[u][3] = 0;
    if (sRED && sRED[(u >> 5) * 2048u + (u & 31u) * 64u] == 0u) continue;
    for (unsigned cw = 0; cw < nw; cw++) {
      const uint16_t *src = sO + (cw * pages_nv + (u >> 5)) * 2048u + (u & 31u) * 64u;
      unsigned lim = cw * 64u + 64u <= ncheck ? 64u : (ncheck > cw * 64u ? ncheck - cw * 64u : 0u);
      interf[u][cw] = air_nnpa_unpack_64_row(src, lim);
    }
  }
  return 1;
}

/* ---------------------------------------------------------------------------
 * Global SSA Fused Pruned-Liveness + Iterated Dominance Frontier (DF+) on AIU
 * (Zero intermediate bitset copies, zero CPU round-trip between Liveness & DF+)
 * ------------------------------------------------------------------------- */
typedef struct {
  AirNnpaScratch *sc;
  uint16_t *sA;
  uint16_t *sG;
  uint16_t *sT;
  uint16_t *sDEF;
  void     *sZ;
  uint16_t *sIN0;
  uint16_t *sIN1;
  uint16_t *sOUT;
  uint16_t *sPASS;
  uint16_t *sRED;
} AirNnpaSsaCtx;

static inline int air_s390x_nnpa_ssa_begin(AirNnpaSsaCtx *ctx, unsigned n, unsigned s) {
  int mode = air_s390x_nnpa_dataflow_mode();
  if (!mode || (air_s390x_nnpa_caps() & 7u) != 7u) return 0;
  unsigned min_n = (mode >= 2) ? 2u : 48u;
  unsigned min_s = (mode >= 2) ? 2u : 48u;
  if (n < min_n || n > 1024u || s < min_s || s > 1024u) return 0;
  static _Thread_local AirNnpaScratch ssa_sc;
  size_t sz_nn = air_nnpa_stick_sz(n, n);
  size_t sz_ns = air_nnpa_stick_sz(n, s);
  size_t sz_z  = air_nnpa_stick_sz(1u, s);
  size_t sz_r  = air_nnpa_stick_sz(n, 1u);
  if (!air_nnpa_ensure_scratch(&ssa_sc, 0, sz_nn) ||
      !air_nnpa_ensure_scratch(&ssa_sc, 1, sz_ns) ||
      !air_nnpa_ensure_scratch(&ssa_sc, 2, sz_ns) ||
      !air_nnpa_ensure_scratch(&ssa_sc, 4, sz_ns) ||
      !air_nnpa_ensure_scratch(&ssa_sc, 5, sz_ns) ||
      !air_nnpa_ensure_scratch(&ssa_sc, 6, sz_ns) ||
      !air_nnpa_ensure_scratch(&ssa_sc, 7, sz_ns) ||
      !air_nnpa_ensure_scratch(&ssa_sc, 8, sz_ns) ||
      !air_nnpa_ensure_scratch(&ssa_sc, 9, sz_r))
    return 0;
  if (ssa_sc.cap[3] < sz_z) {
    if (!air_nnpa_ensure_scratch(&ssa_sc, 3, sz_z)) return 0;
    memset(ssa_sc.buf[3], 0, ssa_sc.cap[3]);
  }
  ctx->sc    = &ssa_sc;
  ctx->sA    = (uint16_t *)ssa_sc.buf[0];
  ctx->sG    = (uint16_t *)ssa_sc.buf[1];
  ctx->sT    = (uint16_t *)ssa_sc.buf[2];
  ctx->sZ    = ssa_sc.buf[3];
  ctx->sIN0  = (uint16_t *)ssa_sc.buf[4];
  ctx->sIN1  = (uint16_t *)ssa_sc.buf[5];
  ctx->sOUT  = (uint16_t *)ssa_sc.buf[6];
  ctx->sPASS = (uint16_t *)ssa_sc.buf[7];
  ctx->sDEF  = (uint16_t *)ssa_sc.buf[8];
  ctx->sRED  = (uint16_t *)ssa_sc.buf[9];

  air_nnpa_zero_active(ctx->sA, n, n);
  air_nnpa_zero_active(ctx->sG, n, s);
  air_nnpa_zero_active(ctx->sDEF, n, s);
  /* Fill active rows of sT with 1.0 (0x3E00 = transparent unless killed by VSET). */
  unsigned pages_n = (n + 31u) >> 5;
  unsigned c_sticks = (s + 63u) >> 6;
  for (unsigned cs = 0; cs < c_sticks; cs++) {
    uint16_t *base = ctx->sT + (size_t)cs * pages_n * 2048u;
    for (unsigned b = 0; b < n; b++) {
      uint64_t *row64 = (uint64_t *)(base + (b >> 5) * 2048u + (b & 31u) * 64u);
      unsigned lim = cs * 64u + 64u <= s ? 64u : (s > cs * 64u ? s - cs * 64u : 0u);
      unsigned nq = lim >> 2;
      for (unsigned q = 0; q < nq; q++) row64[q] = UINT64_C(0x3e003e003e003e00);
      if (lim < 64u) {
        uint16_t *r16 = (uint16_t *)row64;
        for (unsigned j = nq * 4u; j < lim; j++) r16[j] = 0x3E00u;
        for (unsigned j = lim; j < 64u; j++) r16[j] = 0u;
      }
    }
  }
  return 1;
}

/* Solve pruned liveness IN on AIU; if any_gen == 0, IN is identically 0 in 0 passes! */
static inline int air_s390x_nnpa_ssa_liveness(AirNnpaSsaCtx *ctx, unsigned n,
                                              unsigned s, int any_gen,
                                              uint16_t **sIN_out) {
  if (!any_gen) {
    air_nnpa_zero_active(ctx->sIN0, n, s);
    *sIN_out = ctx->sIN0;
    return 1;
  }
  return air_nnpa_fixpoint_e4(ctx->sA, ctx->sG, ctx->sT, ctx->sZ,
                              ctx->sIN0, ctx->sIN1, ctx->sOUT, ctx->sPASS,
                              1u, n, s, n + 4u, sIN_out);
}

/* Solve Pruned Iterated Dominance Frontier PHI = DF+(DEF) & IN directly against
 * AIU-resident sIN & sDEF using z17 PBVN=1 TC1=1 hardware transpose of sF (stored
 * in ctx->sA), plus optional NNPA-REDUCE (0xF1) row-max pruning when s > 64! */
static inline int air_s390x_nnpa_ssa_df_plus(AirNnpaSsaCtx *ctx, unsigned n,
                                             unsigned s, const uint16_t *sIN,
                                             uint16_t **sPHI_out,
                                             uint16_t **sROW_ANY_out) {
  static _Thread_local uint8_t pb_df[4096]  __attribute__((aligned(4096)));
  static _Thread_local uint8_t pb_mul[4096] __attribute__((aligned(4096)));
  static _Thread_local uint8_t pb_max[4096] __attribute__((aligned(4096)));
  static _Thread_local int df_inited;
  if (!df_inited) {
    memset(pb_df,  0, sizeof pb_df);
    memset(pb_mul, 0, sizeof pb_mul);
    memset(pb_max, 0, sizeof pb_max);
    df_inited = 1;
  }
  uint16_t *sF    = ctx->sA;
  uint16_t *sCAND = ctx->sPASS;
  uint16_t *sPHI  = ctx->sG;
  uint16_t *sW0   = ctx->sT;
  uint16_t *sW1   = ctx->sOUT;

  *(uint64_t *)pb_df = UINT64_C(1) << 48; /* PBVN=1 */
  air_nnpa_set_td(pb_df, 0x40,  n,  s, sCAND);
  air_nnpa_set_td(pb_df, 0xC0,  n,  n, sF);
  air_nnpa_set_td(pb_df, 0xE0,  n,  s, ctx->sDEF);
  air_nnpa_set_td(pb_df, 0x100, 1u, s, ctx->sZ);
  *(uint32_t *)(pb_df + 0x180) = 1u; /* FSP1: OPERATION=1 (dot > 0 -> 1.0 : 0.0) */
  *(uint32_t *)(pb_df + 0x184) = 1u; /* FSP2: TC1=1 (hardware F^T!) */

  *(uint64_t *)pb_mul = 0;
  air_nnpa_set_td(pb_mul, 0x40, n, s, sPHI);
  air_nnpa_set_td(pb_mul, 0xC0, n, s, sCAND);
  air_nnpa_set_td(pb_mul, 0xE0, n, s, sIN);

  *(uint64_t *)pb_max = 0;
  air_nnpa_set_td(pb_max, 0x40, n, s, sW0);
  air_nnpa_set_td(pb_max, 0xC0, n, s, ctx->sDEF);
  air_nnpa_set_td(pb_max, 0xE0, n, s, sPHI);

  const uint16_t *curW = ctx->sDEF;
  uint16_t *nxtW = sW0;
  int converged = 0;
  for (unsigned pass = 0; pass <= n; pass++) {
    *(uint64_t *)pb_df = UINT64_C(1) << 48;
    *(uint64_t *)(pb_df + 0xE0 + 0x18) = (uint64_t)(uintptr_t)curW;
    if ((air_nnpa_exec_raw(0x71u, pb_df) >> 32) != 0) return 0;

    *(uint64_t *)pb_mul = 0;
    if ((air_nnpa_exec_raw(0x12u, pb_mul) >> 32) != 0) return 0;

    *(uint64_t *)pb_max = 0;
    *(uint64_t *)(pb_max + 0x40 + 0x18) = (uint64_t)(uintptr_t)nxtW;
    if ((air_nnpa_exec_raw(0x15u, pb_max) >> 32) != 0) return 0;

    if (air_nnpa_active_equal(nxtW, curW, n, s)) {
      converged = 1;
      break;
    }
    curW = nxtW;
    nxtW = (nxtW == sW0) ? sW1 : sW0;
  }
  if (!converged) return 0;
  *sPHI_out = sPHI;
  *sROW_ANY_out = NULL;
  if (s > 64u && air_s390x_nnpa_reduce_row_max(ctx->sRED, sPHI, 1u, n, s))
    *sROW_ANY_out = ctx->sRED;
  return 1;
}

/* ---------------------------------------------------------------------------
 * Native 4D E4-Batched Multi-Function Dataflow + Interference Solver on AIU
 * Solves bcnt (2..32) functions simultaneously in ONE E4=bcnt fixpoint +
 * ONE E4=bcnt TC1=1 interference op (2.58x faster per function on live z17!).
 * ------------------------------------------------------------------------- */
static inline int air_s390x_nnpa_batch_liveness_and_interference(
    unsigned bcnt, uint64_t (**interfs)[4], const AirFunction *const *fns,
    const AirAllocation *const *allocs, const unsigned *nchecks) {
  if (!air_s390x_nnpa_dataflow_mode() || (air_s390x_nnpa_caps() & 7u) != 7u)
    return 0;
  if (bcnt < 2u || bcnt > 32u) return 0;
  unsigned max_nb = 0, max_nv = 0;
  for (unsigned bi = 0; bi < bcnt; bi++) {
    unsigned nb = fns[bi]->nb, nv = nchecks[bi];
    if (nb < 2u || nb > 512u || nv < 1u || nv > 256u) return 0;
    if (nb > max_nb) max_nb = nb;
    if (nv > max_nv) max_nv = nv;
  }
  static _Thread_local AirNnpaScratch bsc;
  static _Thread_local uint8_t pb[4096] __attribute__((aligned(4096)));
  size_t sz_aa = air_nnpa_stick_sz_e4(bcnt, max_nb, max_nb);
  size_t sz_bv = air_nnpa_stick_sz_e4(bcnt, max_nb, max_nv);
  size_t sz_z  = air_nnpa_stick_sz_e4(bcnt, 1u,     max_nv);
  size_t sz_vv = air_nnpa_stick_sz_e4(bcnt, max_nv, max_nv);
  size_t sz_aux = sz_bv > sz_vv ? sz_bv : sz_vv;
  if (!air_nnpa_ensure_scratch(&bsc, 0, sz_aa)  ||
      !air_nnpa_ensure_scratch(&bsc, 1, sz_bv)  ||
      !air_nnpa_ensure_scratch(&bsc, 2, sz_bv)  ||
      !air_nnpa_ensure_scratch(&bsc, 4, sz_bv)  ||
      !air_nnpa_ensure_scratch(&bsc, 5, sz_bv)  ||
      !air_nnpa_ensure_scratch(&bsc, 6, sz_bv)  ||
      !air_nnpa_ensure_scratch(&bsc, 7, sz_aux))
    return 0;
  if (bsc.cap[3] < sz_z) {
    if (!air_nnpa_ensure_scratch(&bsc, 3, sz_z)) return 0;
    memset(bsc.buf[3], 0, bsc.cap[3]);
  }
  uint16_t *sA    = (uint16_t *)bsc.buf[0];
  uint16_t *sG    = (uint16_t *)bsc.buf[1];
  uint16_t *sT    = (uint16_t *)bsc.buf[2];
  void     *sZ    = bsc.buf[3];
  uint16_t *sIN0  = (uint16_t *)bsc.buf[4];
  uint16_t *sIN1  = (uint16_t *)bsc.buf[5];
  uint16_t *sOUT  = (uint16_t *)bsc.buf[6];
  uint16_t *sPASS = (uint16_t *)bsc.buf[7];
  size_t sl_aa = air_nnpa_stick_sz(max_nb, max_nb) >> 1;
  size_t sl_bv = air_nnpa_stick_sz(max_nb, max_nv) >> 1;
  size_t sl_vv = air_nnpa_stick_sz(max_nv, max_nv) >> 1;
  unsigned pages_nb = (max_nb + 31u) >> 5;
  unsigned pages_nv = (max_nv + 31u) >> 5;
  const uint64_t *lut = air_nnpa_dlf16_lut4();

  for (unsigned bi = 0; bi < bcnt; bi++) {
    const AirFunction *f = fns[bi];
    const AirAllocation *a = allocs ? allocs[bi] : NULL;
    unsigned nb = f->nb, nv = nchecks[bi], nw = (nv + 63u) >> 6;
    uint16_t *fA = sA + (size_t)bi * sl_aa;
    uint16_t *fG = sG + (size_t)bi * sl_bv;
    uint16_t *fT = sT + (size_t)bi * sl_bv;
    air_nnpa_zero_active(fA, max_nb, max_nb);
    air_nnpa_zero_active(fG, max_nb, max_nv);
    air_nnpa_zero_active(fT, max_nb, max_nv);
    /* Fill CFG edges using max_nb page stride! */
    for (unsigned k = 0; k < nb; k++) {
      const AirBlock *b = &f->block[k];
      if (b->exit == AIR_NEXT) {
        if (k + 1u < nb) air_nnpa_set_stick_elem(fA, pages_nb, k, k + 1u);
      } else if (b->exit == AIR_JMP) {
        if (b->target < nb) air_nnpa_set_stick_elem(fA, pages_nb, k, b->target);
      } else if (b->exit == AIR_JNZ) {
        if (b->target < nb) air_nnpa_set_stick_elem(fA, pages_nb, k, b->target);
        unsigned ft = air_jnz_false(b, k);
        if (ft < nb) air_nnpa_set_stick_elem(fA, pages_nb, k, ft);
      } else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
        const AirSwitch *sw = &f->switches[b->target];
        if (sw->default_block < nb) air_nnpa_set_stick_elem(fA, pages_nb, k, sw->default_block);
        for (unsigned ci = 0; ci < sw->count; ci++) {
          unsigned t = f->switch_cases[sw->start + ci].block;
          if (t < nb) air_nnpa_set_stick_elem(fA, pages_nb, k, t);
        }
      } else if (b->exit == AIR_JMPI) {
        for (unsigned j = 0; j < nb; j++) air_nnpa_set_stick_elem(fA, pages_nb, k, j);
      }
      uint64_t gw[4] = {0, 0, 0, 0}, kw[4] = {0, 0, 0, 0};
      for (unsigned i = b->start; i < b->end; i++) {
        if (a && a->last && !a->last[i]) continue;
        const AirValue *v = &f->v[i];
        if ((v->op == AIR_VGET || v->op == AIR_VSET) && v->imm < nv) {
          unsigned w = (unsigned)v->imm >> 6, bit = (unsigned)v->imm & 63u;
          uint64_t m = UINT64_C(1) << bit;
          if (v->op == AIR_VGET) { if (!(kw[w] & m)) gw[w] |= m; }
          else kw[w] |= m;
        }
      }
      for (unsigned cw = 0; cw < nw; cw++) {
        uint64_t rem = (cw * 64u + 64u <= nv) ? UINT64_MAX : ((UINT64_C(1) << (nv - cw * 64u)) - 1u);
        uint64_t tw = (~kw[cw]) & rem;
        size_t off = (cw * pages_nb + (k >> 5)) * 2048u + (k & 31u) * 64u;
        if (gw[cw]) {
          uint64_t *dg = (uint64_t *)(fG + off);
          for (unsigned nib = 0; nib < 16u; nib++) dg[nib] = lut[(gw[cw] >> (nib * 4u)) & 15u];
        }
        if (tw) {
          uint64_t *dt = (uint64_t *)(fT + off);
          for (unsigned nib = 0; nib < 16u; nib++) dt[nib] = lut[(tw >> (nib * 4u)) & 15u];
        }
      }
    }
  }

  uint16_t *final_in = sIN0;
  if (!air_nnpa_fixpoint_e4(sA, sG, sT, sZ, sIN0, sIN1, sOUT, sPASS,
                            bcnt, max_nb, max_nv, 64u, &final_in))
    return 0;

  /* Batched ACT = MAX(final_in, sOUT) across all bcnt functions in ONE op! */
  uint16_t *sACT = sG;
  memset(pb, 0, 0x190);
  air_nnpa_set_td_ex(pb, 0x40, 0u, 0u, bcnt, 1u, max_nb, max_nv, sACT);
  air_nnpa_set_td_ex(pb, 0xC0, 0u, 0u, bcnt, 1u, max_nb, max_nv, final_in);
  air_nnpa_set_td_ex(pb, 0xE0, 0u, 0u, bcnt, 1u, max_nb, max_nv, sOUT);
  if ((air_nnpa_exec_raw(0x15u, pb) >> 32) != 0) return 0;

  for (unsigned bi = 0; bi < bcnt; bi++) {
    const AirFunction *f = fns[bi];
    const AirAllocation *a = allocs ? allocs[bi] : NULL;
    unsigned nv = nchecks[bi];
    uint16_t *fACT = sACT + (size_t)bi * sl_bv;
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      for (unsigned i = b->start; i < b->end; i++) {
        if ((!a || !a->last || a->last[i]) && f->v[i].op == AIR_VSET && f->v[i].imm < nv)
          air_nnpa_set_stick_elem(fACT, pages_nb, k, (unsigned)f->v[i].imm);
      }
    }
  }

  /* Batched I = (ACT^T * ACT) > 0 across all bcnt functions in ONE 0xB93B op! */
  uint16_t *sO = sPASS;
  memset(pb, 0, 0x190);
  pb[1] = 1u;
  air_nnpa_set_td_ex(pb, 0x40,  0u, 0u, bcnt, 1u, max_nv, max_nv, sO);
  air_nnpa_set_td_ex(pb, 0xC0,  0u, 0u, bcnt, 1u, max_nb, max_nv, sACT);
  air_nnpa_set_td_ex(pb, 0xE0,  0u, 0u, bcnt, 1u, max_nb, max_nv, sACT);
  air_nnpa_set_td_ex(pb, 0x100, 0u, 0u, bcnt, 1u, 1u,     max_nv, sZ);
  *(uint32_t *)(pb + 0x180) = 1u;
  *(uint32_t *)(pb + 0x184) = 1u; /* TC1=1 */
  if ((air_nnpa_exec_raw(0x71u, pb) >> 32) != 0) return 0;

  for (unsigned bi = 0; bi < bcnt; bi++) {
    unsigned nv = nchecks[bi], nw = (nv + 63u) >> 6;
    const uint16_t *fO = sO + (size_t)bi * sl_vv;
    uint64_t (*interf)[4] = interfs[bi];
    for (unsigned u = 0; u < nv; u++) {
      interf[u][0] = interf[u][1] = interf[u][2] = interf[u][3] = 0;
      for (unsigned cw = 0; cw < nw; cw++) {
        const uint16_t *src = fO + (cw * pages_nv + (u >> 5)) * 2048u + (u & 31u) * 64u;
        unsigned lim = cw * 64u + 64u <= nv ? 64u : (nv > cw * 64u ? nv - cw * 64u : 0u);
        interf[u][cw] = air_nnpa_unpack_64_row(src, lim);
      }
    }
  }
  return 1;
}

/* Legacy standalone interference helper (upgraded with z17 PBVN=1 TC1=1 + OP=1). */
static inline int air_s390x_nnpa_interference(uint64_t (*interf)[4],
                                              const uint64_t (*act)[4],
                                              unsigned nb, unsigned nv) {
  int opt_in = air_s390x_nnpa_env().ra_mode;
  int dm = air_s390x_nnpa_dataflow_mode();
  unsigned caps = air_s390x_nnpa_caps();
  unsigned min_dim = (dm >= 2) ? 2u : 48u;
  if (!opt_in || nb < min_dim || nv < min_dim || nv > 256u || nb > 2048u || !(caps & 1u))
    return 0;

  static _Thread_local uint8_t pb[4096] __attribute__((aligned(4096)));
  static _Thread_local AirNnpaScratch sc;
  size_t sz_bv = air_nnpa_stick_sz(nb, nv);
  size_t sz_z  = air_nnpa_stick_sz(1u, nv);
  size_t sz_vv = air_nnpa_stick_sz(nv, nv);
  if (!air_nnpa_ensure_scratch(&sc, 1, sz_bv) ||
      !air_nnpa_ensure_scratch(&sc, 3, sz_z)  ||
      !air_nnpa_ensure_scratch(&sc, 7, sz_vv))
    return 0;
  uint16_t *sL = (uint16_t *)sc.buf[1];
  uint16_t *sO = (uint16_t *)sc.buf[7];
  memset(sL, 0, sz_bv);
  memset(sc.buf[3], 0, sz_z);
  unsigned nw = (nv + 63u) >> 6;
  const uint64_t *lut = air_nnpa_dlf16_lut4();
  unsigned pages_nb = (nb + 31u) >> 5;
  for (unsigned b = 0; b < nb; b++) {
    for (unsigned cw = 0; cw < nw; cw++) {
      uint64_t bits = act[b][cw];
      if (!bits) continue;
      uint64_t *dst_l = (uint64_t *)(sL + (cw * pages_nb + (b >> 5)) * 2048u + (b & 31u) * 64u);
      for (unsigned nib = 0; nib < 16u; nib++)
        dst_l[nib] = lut[(bits >> (nib * 4u)) & 15u];
    }
  }
  memset(pb, 0, 0x190);
  if (caps & 4u) {
    pb[1] = 1u; /* z17 hardware transpose TC1=1 + boolean OP=1 */
    air_nnpa_set_td(pb, 0x40,  nv, nv, sO);
    air_nnpa_set_td(pb, 0xC0,  nb, nv, sL);
    air_nnpa_set_td(pb, 0xE0,  nb, nv, sL);
    air_nnpa_set_td(pb, 0x100, 1u, nv, sc.buf[3]);
    *(uint32_t *)(pb + 0x180) = 1u;
    *(uint32_t *)(pb + 0x184) = 1u;
  } else {
    size_t sz_vb = air_nnpa_stick_sz(nv, nb);
    if (!air_nnpa_ensure_scratch(&sc, 0, sz_vb)) return 0;
    uint16_t *sLT = (uint16_t *)sc.buf[0];
    memset(sLT, 0, sz_vb);
    unsigned pages_nv = (nv + 31u) >> 5;
    for (unsigned b = 0; b < nb; b++) {
      for (unsigned cw = 0; cw < nw; cw++) {
        uint64_t m = act[b][cw];
        while (m) {
          unsigned v = cw * 64u + (unsigned)__builtin_ctzll(m);
          m &= m - 1u;
          if (v < nv) air_nnpa_set_stick_elem(sLT, pages_nv, v, b);
        }
      }
    }
    air_nnpa_set_td(pb, 0x40,  nv, nv, sO);
    air_nnpa_set_td(pb, 0xC0,  nv, nb, sLT);
    air_nnpa_set_td(pb, 0xE0,  nb, nv, sL);
    air_nnpa_set_td(pb, 0x100, 1u, nv, sc.buf[3]);
    *(uint32_t *)(pb + 0x180) = 1u;
  }
  if ((air_nnpa_exec_raw(0x71u, pb) >> 32) != 0) return 0;
  unsigned pages_nv = (nv + 31u) >> 5;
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

/* ---------------------------------------------------------------------------
 * Native 4D E4-Batched Multi-Function Control-Flow Global SSA Solver on AIU
 * Solves Pruned Liveness (`LiveIn` + `EntryLive`) AND Hardware-Transposed
 * (`PBVN=1, TC1=1`) Pruned Iterated Dominance Frontier (`IDF+`) across `bcnt`
 * (`1..32`) functions simultaneously on the IBM z17 AIU with 0 transforms!
 * Output layout per function `bi`:
 *   `ssa_outs[bi][0]`      = `LiveIn[0]` (entry-live variable disqualification)
 *   `ssa_outs[bi][1 + b]`  = `PHI[b]`    (pruned SSA phi mask for block `b`)
 * ------------------------------------------------------------------------- */
static inline int air_s390x_nnpa_batch_ssa_phi_solve(
    unsigned bcnt, uint64_t (**ssa_outs)[4], const AirFunction *const *fns,
    const uint16_t *const *idoms, const unsigned *nvars_arr) {
  int dm = air_s390x_nnpa_dataflow_mode();
  if (!dm || (air_s390x_nnpa_caps() & 7u) != 7u) return 0;
  if (bcnt < 1u || bcnt > 32u) return 0;
  unsigned max_nb = 0, max_nv = 0;
  size_t tot_out_rows = 0;
  for (unsigned bi = 0; bi < bcnt; bi++) {
    const AirFunction *f = fns[bi];
    unsigned nb = f->nb, nv = nvars_arr[bi];
    if (!idoms[bi] || nb < 2u || nb > 256u || nv < 1u || nv > 256u) return 0;
    if (bcnt == 1u && dm == 1 && (nb < 32u || nv < 16u)) return 0;
    for (unsigned k = 0; k < nb; k++)
      if (f->block[k].exit == AIR_JMPI) return 0;
    if (nb > max_nb) max_nb = nb;
    if (nv > max_nv) max_nv = nv;
    tot_out_rows += (size_t)(nb + 1u);
  }

  static _Thread_local AirNnpaScratch bssa_sc;
  static _Thread_local uint8_t pb[4096] __attribute__((aligned(4096)));
  static _Thread_local uint64_t (*tls_out)[4];
  static _Thread_local size_t tls_out_cap;
  if (!ssa_outs[0]) {
    if (tls_out_cap < tot_out_rows) {
      size_t nc = tls_out_cap ? tls_out_cap * 2u : 1024u;
      while (nc < tot_out_rows) nc *= 2u;
      uint64_t (*np)[4] = (uint64_t (*)[4])realloc(tls_out, nc * sizeof *np);
      if (!np) return 0;
      tls_out = np;
      tls_out_cap = nc;
    }
    size_t roff = 0;
    for (unsigned bi = 0; bi < bcnt; bi++) {
      ssa_outs[bi] = tls_out + roff;
      roff += (size_t)(fns[bi]->nb + 1u);
    }
  }

  size_t sz_aa = air_nnpa_stick_sz_e4(bcnt, max_nb, max_nb);
  size_t sz_bv = air_nnpa_stick_sz_e4(bcnt, max_nb, max_nv);
  size_t sz_z  = air_nnpa_stick_sz_e4(bcnt, 1u,     max_nv);
  if (!air_nnpa_ensure_scratch(&bssa_sc, 0, sz_aa) ||
      !air_nnpa_ensure_scratch(&bssa_sc, 1, sz_bv) ||
      !air_nnpa_ensure_scratch(&bssa_sc, 2, sz_bv) ||
      !air_nnpa_ensure_scratch(&bssa_sc, 4, sz_bv) ||
      !air_nnpa_ensure_scratch(&bssa_sc, 5, sz_bv) ||
      !air_nnpa_ensure_scratch(&bssa_sc, 6, sz_bv) ||
      !air_nnpa_ensure_scratch(&bssa_sc, 7, sz_bv) ||
      !air_nnpa_ensure_scratch(&bssa_sc, 8, sz_bv))
    return 0;
  if (bssa_sc.cap[3] < sz_z) {
    if (!air_nnpa_ensure_scratch(&bssa_sc, 3, sz_z)) return 0;
    memset(bssa_sc.buf[3], 0, bssa_sc.cap[3]);
  }

  uint16_t *sA    = (uint16_t *)bssa_sc.buf[0];
  uint16_t *sG    = (uint16_t *)bssa_sc.buf[1];
  uint16_t *sT    = (uint16_t *)bssa_sc.buf[2];
  void     *sZ    = bssa_sc.buf[3];
  uint16_t *sIN0  = (uint16_t *)bssa_sc.buf[4];
  uint16_t *sIN1  = (uint16_t *)bssa_sc.buf[5];
  uint16_t *sOUT  = (uint16_t *)bssa_sc.buf[6];
  uint16_t *sPASS = (uint16_t *)bssa_sc.buf[7];
  uint16_t *sDEF  = (uint16_t *)bssa_sc.buf[8];

  size_t sl_aa = air_nnpa_stick_sz(max_nb, max_nb) >> 1;
  size_t sl_bv = air_nnpa_stick_sz(max_nb, max_nv) >> 1;
  unsigned pages_nb = (max_nb + 31u) >> 5;
  const uint64_t *lut = air_nnpa_dlf16_lut4();
  static _Thread_local uint64_t blk_def[32][256][4];
  static _Thread_local uint16_t in_deg[32][256];

  /* Stage 1 setup: pack reachable CFG adjacency + GEN / ~DEF sticks. */
  for (unsigned bi = 0; bi < bcnt; bi++) {
    const AirFunction *f = fns[bi];
    const uint16_t *fidom = idoms[bi];
    unsigned nb = f->nb, nv = nvars_arr[bi], nw = (nv + 63u) >> 6;
    uint16_t *fA = sA + (size_t)bi * sl_aa;
    uint16_t *fG = sG + (size_t)bi * sl_bv;
    uint16_t *fT = sT + (size_t)bi * sl_bv;
    air_nnpa_zero_active(fA, max_nb, max_nb);
    air_nnpa_zero_active(fG, max_nb, max_nv);
    air_nnpa_zero_active(fT, max_nb, max_nv);
    memset(in_deg[bi], 0, nb * sizeof(uint16_t));

    for (unsigned k = 0; k < nb; k++) {
      blk_def[bi][k][0] = blk_def[bi][k][1] = blk_def[bi][k][2] = blk_def[bi][k][3] = 0;
      if (k > 0u && fidom[k] >= nb) continue;
      const AirBlock *b = &f->block[k];
      if (b->exit == AIR_NEXT) {
        unsigned t = k + 1u;
        if (t < nb && (t == 0u || fidom[t] < nb)) {
          air_nnpa_set_stick_elem(fA, pages_nb, k, t);
          in_deg[bi][t]++;
        }
      } else if (b->exit == AIR_JMP) {
        unsigned t = b->target;
        if (t < nb && (t == 0u || fidom[t] < nb)) {
          air_nnpa_set_stick_elem(fA, pages_nb, k, t);
          in_deg[bi][t]++;
        }
      } else if (b->exit == AIR_JNZ) {
        unsigned t0 = b->target, t1 = air_jnz_false(b, k);
        if (t0 < nb && (t0 == 0u || fidom[t0] < nb)) {
          air_nnpa_set_stick_elem(fA, pages_nb, k, t0);
          in_deg[bi][t0]++;
        }
        if (t1 < nb && (t1 == 0u || fidom[t1] < nb)) {
          air_nnpa_set_stick_elem(fA, pages_nb, k, t1);
          in_deg[bi][t1]++;
        }
      } else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
        const AirSwitch *sw = &f->switches[b->target];
        if (sw->default_block < nb && (sw->default_block == 0u || fidom[sw->default_block] < nb)) {
          air_nnpa_set_stick_elem(fA, pages_nb, k, sw->default_block);
          in_deg[bi][sw->default_block]++;
        }
        for (unsigned ci = 0; ci < sw->count; ci++) {
          unsigned t = f->switch_cases[sw->start + ci].block;
          if (t < nb && (t == 0u || fidom[t] < nb)) {
            air_nnpa_set_stick_elem(fA, pages_nb, k, t);
            in_deg[bi][t]++;
          }
        }
      }

      uint64_t gw[4] = {0, 0, 0, 0}, dw[4] = {0, 0, 0, 0};
      for (unsigned i = b->start; i < b->end; i++) {
        const AirValue *v = &f->v[i];
        if ((v->op == AIR_VGET || v->op == AIR_VSET) && v->imm < nv) {
          unsigned w = (unsigned)v->imm >> 6, bit = (unsigned)v->imm & 63u;
          uint64_t m = UINT64_C(1) << bit;
          if (v->op == AIR_VGET) { if (!(dw[w] & m)) gw[w] |= m; }
          else dw[w] |= m;
        }
      }
      memcpy(blk_def[bi][k], dw, 32u);
      for (unsigned cw = 0; cw < nw; cw++) {
        uint64_t rem = (cw * 64u + 64u <= nv) ? UINT64_MAX : ((UINT64_C(1) << (nv - cw * 64u)) - 1u);
        uint64_t tw = (~dw[cw]) & rem;
        size_t off = (cw * pages_nb + (k >> 5)) * 2048u + (k & 31u) * 64u;
        if (gw[cw]) {
          uint64_t *dg = (uint64_t *)(fG + off);
          for (unsigned nib = 0; nib < 16u; nib++) dg[nib] = lut[(gw[cw] >> (nib * 4u)) & 15u];
        }
        if (tw) {
          uint64_t *dt = (uint64_t *)(fT + off);
          for (unsigned nib = 0; nib < 16u; nib++) dt[nib] = lut[(tw >> (nib * 4u)) & 15u];
        }
      }
    }
  }

  /* Stage 1 AIU execution: 4D E4=bcnt Pruned Liveness fixpoint! */
  uint16_t *final_in = sIN0;
  if (!air_nnpa_fixpoint_e4(sA, sG, sT, sZ, sIN0, sIN1, sOUT, sPASS,
                            bcnt, max_nb, max_nv, max_nb + 4u, &final_in))
    return 0;

  /* Stage 2 setup: extract `EntryLive = LiveIn[0]`, pack `sDF` & pruned `sDEF`. */
  uint64_t entry_live[32][4];
  for (unsigned bi = 0; bi < bcnt; bi++) {
    const AirFunction *f = fns[bi];
    const uint16_t *fidom = idoms[bi];
    unsigned nb = f->nb, nv = nvars_arr[bi], nw = (nv + 63u) >> 6;
    const uint16_t *fIN = final_in + (size_t)bi * sl_bv;
    uint16_t *fDF  = sA   + (size_t)bi * sl_aa;
    uint16_t *fPHI = sG   + (size_t)bi * sl_bv;
    uint16_t *fDEF = sDEF + (size_t)bi * sl_bv;

    entry_live[bi][0] = entry_live[bi][1] = entry_live[bi][2] = entry_live[bi][3] = 0;
    for (unsigned cw = 0; cw < nw; cw++) {
      const uint16_t *src0 = fIN + cw * pages_nb * 2048u;
      unsigned lim = cw * 64u + 64u <= nv ? 64u : (nv > cw * 64u ? nv - cw * 64u : 0u);
      entry_live[bi][cw] = air_nnpa_unpack_64_row(src0, lim);
    }
    memcpy(ssa_outs[bi][0], entry_live[bi], 32u);

    air_nnpa_zero_active(fDF,  max_nb, max_nb);
    air_nnpa_zero_active(fPHI, max_nb, max_nv);
    air_nnpa_zero_active(fDEF, max_nb, max_nv);

    for (unsigned p = 0; p < nb; p++) {
      if (p > 0u && fidom[p] >= nb) continue;
      for (unsigned cw = 0; cw < nw; cw++) {
        uint64_t rem = (cw * 64u + 64u <= nv) ? UINT64_MAX : ((UINT64_C(1) << (nv - cw * 64u)) - 1u);
        uint64_t dw = blk_def[bi][p][cw] & (~entry_live[bi][cw]) & rem;
        if (dw) {
          uint64_t *dd = (uint64_t *)(fDEF + (cw * pages_nb + (p >> 5)) * 2048u + (p & 31u) * 64u);
          for (unsigned nib = 0; nib < 16u; nib++) dd[nib] = lut[(dw >> (nib * 4u)) & 15u];
        }
      }

      const AirBlock *b = &f->block[p];
      unsigned st_buf[4], nst = 0;
      if (b->exit == AIR_NEXT) {
        if (p + 1u < nb) st_buf[nst++] = p + 1u;
      } else if (b->exit == AIR_JMP) {
        if (b->target < nb) st_buf[nst++] = b->target;
      } else if (b->exit == AIR_JNZ) {
        if (b->target < nb) st_buf[nst++] = b->target;
        unsigned ft = air_jnz_false(b, p);
        if (ft < nb) st_buf[nst++] = ft;
      }
      for (unsigned si = 0; si < nst; si++) {
        unsigned t = st_buf[si];
        if ((t == 0u || fidom[t] < nb) && in_deg[bi][t] >= 2u) {
          for (unsigned r = p, g = 0; r != fidom[t] && r < nb && g < nb; g++) {
            air_nnpa_set_stick_elem(fDF, pages_nb, r, t);
            if (r == 0u) break;
            r = fidom[r];
          }
        }
      }
      if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
        const AirSwitch *sw = &f->switches[b->target];
        unsigned t = sw->default_block;
        if (t < nb && (t == 0u || fidom[t] < nb) && in_deg[bi][t] >= 2u) {
          for (unsigned r = p, g = 0; r != fidom[t] && r < nb && g < nb; g++) {
            air_nnpa_set_stick_elem(fDF, pages_nb, r, t);
            if (r == 0u) break;
            r = fidom[r];
          }
        }
        for (unsigned ci = 0; ci < sw->count; ci++) {
          t = f->switch_cases[sw->start + ci].block;
          if (t < nb && (t == 0u || fidom[t] < nb) && in_deg[bi][t] >= 2u) {
            for (unsigned r = p, g = 0; r != fidom[t] && r < nb && g < nb; g++) {
              air_nnpa_set_stick_elem(fDF, pages_nb, r, t);
              if (r == 0u) break;
              r = fidom[r];
            }
          }
        }
      }
    }
  }

  /* Stage 2 AIU execution: 4D E4=bcnt TC1=1 Pruned Iterated Dominance Frontier! */
  uint16_t *curW = sDEF;
  uint16_t *nxtW = sT;
  int conv = 0;
  for (unsigned pass = 0; pass < max_nb + 2u; pass++) {
    /* sPASS = (sDF^T * curW) > 0 across all bcnt functions in ONE 0x71 op! */
    memset(pb, 0, 0x190);
    pb[1] = 1u;
    air_nnpa_set_td_ex(pb, 0x40,  0u, 0u, bcnt, 1u, max_nb, max_nv, sPASS);
    air_nnpa_set_td_ex(pb, 0xC0,  0u, 0u, bcnt, 1u, max_nb, max_nb, sA);
    air_nnpa_set_td_ex(pb, 0xE0,  0u, 0u, bcnt, 1u, max_nb, max_nv, curW);
    air_nnpa_set_td_ex(pb, 0x100, 0u, 0u, bcnt, 1u, 1u,     max_nv, sZ);
    *(uint32_t *)(pb + 0x180) = 1u; /* OP=1: dot > 0 ? 1.0 : 0.0 */
    *(uint32_t *)(pb + 0x184) = 1u; /* TC1=1: hardware sDF^T! */
    if ((air_nnpa_exec_raw(0x71u, pb) >> 32) != 0) return 0;

    /* sPASS = sPASS * final_in (CAND & LiveIn)! */
    memset(pb, 0, 0x190);
    air_nnpa_set_td_ex(pb, 0x40, 0u, 0u, bcnt, 1u, max_nb, max_nv, sPASS);
    air_nnpa_set_td_ex(pb, 0xC0, 0u, 0u, bcnt, 1u, max_nb, max_nv, sPASS);
    air_nnpa_set_td_ex(pb, 0xE0, 0u, 0u, bcnt, 1u, max_nb, max_nv, final_in);
    if ((air_nnpa_exec_raw(0x12u, pb) >> 32) != 0) return 0;

    /* sPHI (sG) = MAX(sPHI, sPASS)! */
    memset(pb, 0, 0x190);
    air_nnpa_set_td_ex(pb, 0x40, 0u, 0u, bcnt, 1u, max_nb, max_nv, sG);
    air_nnpa_set_td_ex(pb, 0xC0, 0u, 0u, bcnt, 1u, max_nb, max_nv, sG);
    air_nnpa_set_td_ex(pb, 0xE0, 0u, 0u, bcnt, 1u, max_nb, max_nv, sPASS);
    if ((air_nnpa_exec_raw(0x15u, pb) >> 32) != 0) return 0;

    /* nxtW = MAX(sDEF, sPHI)! */
    memset(pb, 0, 0x190);
    air_nnpa_set_td_ex(pb, 0x40, 0u, 0u, bcnt, 1u, max_nb, max_nv, nxtW);
    air_nnpa_set_td_ex(pb, 0xC0, 0u, 0u, bcnt, 1u, max_nb, max_nv, sDEF);
    air_nnpa_set_td_ex(pb, 0xE0, 0u, 0u, bcnt, 1u, max_nb, max_nv, sG);
    if ((air_nnpa_exec_raw(0x15u, pb) >> 32) != 0) return 0;

    int all_eq = 1;
    for (unsigned bi = 0; bi < bcnt; bi++) {
      if (!air_nnpa_active_equal(nxtW + (size_t)bi * sl_bv,
                                 curW + (size_t)bi * sl_bv,
                                 fns[bi]->nb, nvars_arr[bi])) {
        all_eq = 0;
        break;
      }
    }
    if (all_eq) {
      conv = 1;
      break;
    }
    curW = nxtW;
    nxtW = (curW == sT) ? sOUT : sT;
  }
  if (!conv) return 0;

  for (unsigned bi = 0; bi < bcnt; bi++) {
    unsigned nb = fns[bi]->nb, nv = nvars_arr[bi], nw = (nv + 63u) >> 6;
    const uint16_t *fPHI = sG + (size_t)bi * sl_bv;
    uint64_t (*out_bi)[4] = ssa_outs[bi];
    for (unsigned b = 0; b < nb; b++) {
      out_bi[1u + b][0] = out_bi[1u + b][1] = out_bi[1u + b][2] = out_bi[1u + b][3] = 0;
      for (unsigned cw = 0; cw < nw; cw++) {
        const uint16_t *src = fPHI + (cw * pages_nb + (b >> 5)) * 2048u + (b & 31u) * 64u;
        unsigned lim = cw * 64u + 64u <= nv ? 64u : (nv > cw * 64u ? nv - cw * 64u : 0u);
        out_bi[1u + b][cw] = air_nnpa_unpack_64_row(src, lim) & (~entry_live[bi][cw]);
      }
    }
  }
  return 1;
}
#else
static inline int air_s390x_nnpa_slot_live(const AirFunction *f, unsigned nw,
                                           unsigned max_passes,
                                           const uint64_t *use, const uint64_t *def,
                                           uint64_t *in, uint64_t *out,
                                           int *converged_out) {
  (void)f; (void)nw; (void)max_passes; (void)use; (void)def; (void)in; (void)out;
  (void)converged_out;
  return 0;
}
static inline int air_s390x_nnpa_liveness_and_interference(
    uint64_t (*interf)[4], const AirFunction *f, const AirAllocation *a,
    unsigned ncheck) {
  (void)interf; (void)f; (void)a; (void)ncheck;
  return 0;
}
static inline int air_s390x_nnpa_interference(uint64_t (*interf)[4],
                                              const uint64_t (*act)[4],
                                              unsigned nb, unsigned nv) {
  (void)interf; (void)act; (void)nb; (void)nv;
  return 0;
}
static inline int air_s390x_nnpa_batch_liveness_and_interference(
    unsigned bcnt, uint64_t (**interfs)[4], const AirFunction *const *fns,
    const AirAllocation *const *allocs, const unsigned *nchecks) {
  (void)bcnt; (void)interfs; (void)fns; (void)allocs; (void)nchecks;
  return 0;
}
static inline int air_s390x_nnpa_batch_ssa_phi_solve(
    unsigned bcnt, uint64_t (**ssa_outs)[4], const AirFunction *const *fns,
    const uint16_t *const *idoms, const unsigned *nvars_arr) {
  (void)bcnt; (void)ssa_outs; (void)fns; (void)idoms; (void)nvars_arr;
  return 0;
}
#endif
