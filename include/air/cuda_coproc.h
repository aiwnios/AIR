/* Zero-copy NVIDIA CUDA Driver-API + inline PTX compiler-coprocessor backend
 * for AIR (`AirCoprocOps`: global liveness fixpoint + fused interference +
 * multi-function `gridDim.x = bcnt` parallel SM batching).
 *
 * Dynamically loads `libcuda.so.1` (or WSL2 `/usr/lib/wsl/lib/libcuda.so.1`) via
 * `dlopen` so zero `-lcuda` or `nvcc` build dependencies are required, and uses
 * `CU_MEMHOSTALLOC_PORTABLE | CU_MEMHOSTALLOC_DEVICEMAP` Unified Virtual
 * Addressing (`h_ptr == d_ptr`) so flat AIR arrays are read/written with zero
 * `cuMemcpy` calls.
 *
 * Controlled by `AIR_CUDA_COPROC` or `air_cuda_coproc_set_mode()` (`aircc --air-cuda-coproc`):
 *  - unset / "0": disabled by default (avoids ~100ms discrete GPU `cuInit` in `aircc`)
 *  - "1": enabled on large CFGs (`nb * nw >= 64`) and multi-function batches
 *  - "2" / "force": enabled on all `nb >= 2` (for testing & benchmarking). */
#pragma once
#include "block_ir.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if (defined(__x86_64__) || defined(__aarch64__)) && defined(__linux__) && !defined(__ANDROID__)

typedef int AirCUresult;
typedef int AirCUdevice;
typedef void *AirCUcontext, *AirCUmodule, *AirCUfunction;
typedef uint64_t AirCUdeviceptr;

#define AIR_CUDA_WEAK __attribute__((weak))
extern AirCUresult cuInit(unsigned) AIR_CUDA_WEAK;
extern AirCUresult cuDeviceGet(AirCUdevice *, int) AIR_CUDA_WEAK;
extern AirCUresult cuDeviceGetName(char *, int, AirCUdevice) AIR_CUDA_WEAK;
extern AirCUresult cuDevicePrimaryCtxRetain(AirCUcontext *, AirCUdevice) AIR_CUDA_WEAK;
extern AirCUresult cuDevicePrimaryCtxSetFlags_v2(AirCUdevice, unsigned) AIR_CUDA_WEAK;
extern AirCUresult cuCtxSetCurrent(AirCUcontext) AIR_CUDA_WEAK;
extern AirCUresult cuModuleLoadData(AirCUmodule *, const void *) AIR_CUDA_WEAK;
extern AirCUresult cuModuleGetFunction(AirCUfunction *, AirCUmodule, const char *) AIR_CUDA_WEAK;
extern AirCUresult cuFuncSetAttribute(AirCUfunction, int, int) AIR_CUDA_WEAK;
extern AirCUresult cuMemHostAlloc(void **, size_t, unsigned) AIR_CUDA_WEAK;
extern AirCUresult cuMemFreeHost(void *) AIR_CUDA_WEAK;
extern AirCUresult cuMemAlloc_v2(AirCUdeviceptr *, size_t) AIR_CUDA_WEAK;
extern AirCUresult cuMemFree_v2(AirCUdeviceptr) AIR_CUDA_WEAK;
extern AirCUresult cuMemcpyHtoD_v2(AirCUdeviceptr, const void *, size_t) AIR_CUDA_WEAK;
extern AirCUresult cuMemcpyDtoH_v2(void *, AirCUdeviceptr, size_t) AIR_CUDA_WEAK;
extern AirCUresult cuMemHostGetDevicePointer_v2(AirCUdeviceptr *, void *, unsigned) AIR_CUDA_WEAK;
extern AirCUresult cuLaunchKernel(AirCUfunction, unsigned, unsigned, unsigned,
                                  unsigned, unsigned, unsigned, unsigned,
                                  void *, void **, void **) AIR_CUDA_WEAK;
extern AirCUresult cuCtxSynchronize(void) AIR_CUDA_WEAK;

typedef struct {
  int ready; /* 0=uninit, 1=ok, -1=unavail */
  int max_dyn_smem;
  char dev_name[96];
  AirCUdevice dev;
  AirCUcontext ctx;
  AirCUmodule mod;
  AirCUfunction fn_slot_live;
  AirCUfunction fn_mega_batch;
  AirCUfunction fn_simt1024;
} AirCudaState;

/* Two sm_50 PTX kernels:
 *  1) air_ptx_slot_live: single-launch in-SRAM double-buffered backward liveness
 *     fixpoint (up to nb*nw <= 2048 u64 words = 16KB x 2 buffers in shared SRAM).
 *  2) air_ptx_batch_interf: gridDim.x = bcnt CTAs (1 CTA per function across SMs!),
 *     solves full backward liveness fixpoint + ACT + 256-thread register-accumulated
 *     boolean interference I = (ACT^T * ACT) > 0 in ONE single GPU kernel launch! */
#if defined(__clang__)
#  pragma clang diagnostic push
#  pragma clang diagnostic ignored "-Wc23-extensions"
#endif
static const unsigned char AIR_CUDA_PTX_SRC[] = {
#if defined(__has_embed) && !defined(__APPLE__)
#  embed "cuda_coproc.ptx"
  ,
#endif
  0
};
#if defined(__clang__)
#  pragma clang diagnostic pop
#endif

static inline int *air_cuda_coproc_mode_slot(void) {
  static int mode = -1;
  return &mode;
}

static inline void air_cuda_coproc_set_mode(int m) {
  __atomic_store_n(air_cuda_coproc_mode_slot(), m < 0 ? 0 : (m > 2 ? 2 : m),
                   __ATOMIC_RELEASE);
}

static inline int air_cuda_coproc_mode(void) {
  int *slot = air_cuda_coproc_mode_slot();
  int mode = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
  if (__builtin_expect(mode >= 0, 1)) return mode;
  const char *e = getenv("AIR_CUDA_COPROC");
  /* PCIe/WSL discrete GPUs default disabled (0) so aircc / short CLI compiles
   * never pay cuInit(0); on-chip unified-memory AIU (IBM z17) defaults ON. */
  if (!e || e[0] == '\0' || e[0] == '0') mode = 0;
  else if (e[0] == '2' || e[0] == 'f' || e[0] == 'F') mode = 2;
  else mode = 1;
  __atomic_store_n(slot, mode, __ATOMIC_RELEASE);
  return mode;
}

static inline AirCudaState *air_cuda_state(void) {
  static AirCudaState st;
  if (st.ready != 0) return st.ready > 0 ? &st : NULL;
  if (!AIR_CUDA_PTX_SRC[0] || !air_cuda_coproc_mode() || !cuInit || !cuDeviceGet ||
      !cuDevicePrimaryCtxRetain || !cuCtxSetCurrent || !cuModuleLoadData ||
      !cuModuleGetFunction || !cuMemHostAlloc || !cuMemHostGetDevicePointer_v2 ||
      !cuLaunchKernel || !cuCtxSynchronize) {
    st.ready = -1;
    return NULL;
  }
  if (cuInit(0) != 0 || cuDeviceGet(&st.dev, 0) != 0) {
    st.ready = -1;
    return NULL;
  }
  if (cuDeviceGetName) cuDeviceGetName(st.dev_name, (int)sizeof st.dev_name, st.dev);
  if (cuDevicePrimaryCtxSetFlags_v2) (void)cuDevicePrimaryCtxSetFlags_v2(st.dev, 0x08u);
  if (cuDevicePrimaryCtxRetain(&st.ctx, st.dev) != 0 ||
      cuCtxSetCurrent(st.ctx) != 0 ||
      cuModuleLoadData(&st.mod, AIR_CUDA_PTX_SRC) != 0 ||
      cuModuleGetFunction(&st.fn_slot_live, st.mod, "air_ptx_slot_live") != 0 ||
      cuModuleGetFunction(&st.fn_mega_batch, st.mod, "air_ptx_mega_batch_sram") != 0 ||
      cuModuleGetFunction(&st.fn_simt1024, st.mod, "air_ptx_mega_batch_simt1024") != 0) {
    st.ready = -1;
    return NULL;
  }
  /* Opt-in up to 96 KB dynamic __shared__ SRAM per SM on Volta/Turing/Ampere/Ada/Hopper! */
  st.max_dyn_smem = 49152;
  if (cuFuncSetAttribute) {
    (void)cuFuncSetAttribute(st.fn_simt1024, 8, 98304);
    if (cuFuncSetAttribute(st.fn_mega_batch, 8 /* MAX_DYNAMIC_SHARED_SIZE_BYTES */, 98304) == 0)
      st.max_dyn_smem = 98304;
    else if (cuFuncSetAttribute(st.fn_mega_batch, 8, 65536) == 0) {
      (void)cuFuncSetAttribute(st.fn_simt1024, 8, 65536);
      st.max_dyn_smem = 65536;
    }
  }
  st.ready = 1;
  return &st;
}

typedef struct {
  void *h_ptr;
  AirCUdeviceptr d_ptr;
  size_t cap;
} AirCudaZeroCopyArena;

static inline int air_cuda_arena_ensure(AirCudaZeroCopyArena *ar, size_t need) {
  if (ar->cap >= need) return 1;
  size_t sz = (need + 65535u) & ~(size_t)65535u;
  void *hp = NULL;
  AirCUdeviceptr dp = 0;
  /* 1 | 2 = CU_MEMHOSTALLOC_PORTABLE | CU_MEMHOSTALLOC_DEVICEMAP (zero-copy UVA!) */
  if (cuMemHostAlloc(&hp, sz, 1u | 2u) != 0 ||
      cuMemHostGetDevicePointer_v2(&dp, hp, 0) != 0) {
    if (hp && cuMemFreeHost) cuMemFreeHost(hp);
    return 0;
  }
  if (ar->h_ptr && cuMemFreeHost) cuMemFreeHost(ar->h_ptr);
  ar->h_ptr = hp;
  ar->d_ptr = dp;
  ar->cap = sz;
  return 1;
}

static inline int air_cuda_build_csr(const AirFunction *f, int allow_jmpi,
                                     uint32_t *off, uint32_t *to,
                                     unsigned max_edges) {
  unsigned nb = f->nb, ned = 0;
  for (unsigned k = 0; k < nb; k++) {
    off[k] = ned;
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_NEXT) {
      if (k + 1u < nb) { if (ned >= max_edges) return 0; to[ned++] = k + 1u; }
    } else if (b->exit == AIR_JMP) {
      if (b->target < nb) { if (ned >= max_edges) return 0; to[ned++] = b->target; }
    } else if (b->exit == AIR_JNZ) {
      if (b->target < nb) { if (ned >= max_edges) return 0; to[ned++] = b->target; }
      unsigned ft = air_jnz_false(b, k);
      if (ft < nb) { if (ned >= max_edges) return 0; to[ned++] = ft; }
    } else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
      const AirSwitch *sw = &f->switches[b->target];
      if (sw->default_block < nb) {
        if (ned >= max_edges) return 0;
        to[ned++] = sw->default_block;
      }
      for (unsigned ci = 0; ci < sw->count; ci++) {
        unsigned t = f->switch_cases[sw->start + ci].block;
        if (t < nb) { if (ned >= max_edges) return 0; to[ned++] = t; }
      }
    } else if (b->exit == AIR_JMPI) {
      if (!allow_jmpi) return 0;
      for (unsigned j = 0; j < nb; j++) {
        if (ned >= max_edges) return 0;
        to[ned++] = j;
      }
    }
  }
  off[nb] = ned;
  return 1;
}

static inline int air_cuda_coproc_slot_live(const AirFunction *f, unsigned nw,
                                            unsigned max_passes,
                                            const uint64_t *use, const uint64_t *def,
                                            uint64_t *in, uint64_t *out,
                                            int *converged_out) {
  int mode = air_cuda_coproc_mode();
  if (!mode) return 0;
  unsigned nb = f->nb;
  if (nb < 2u || nb > 1024u || !nw || nw > 16u || nb * nw > 2048u) return 0;
  if (mode == 1 && nb * nw < 64u) return 0;
  AirCudaState *st = air_cuda_state();
  if (!st || cuCtxSetCurrent(st->ctx) != 0) return 0;

  static _Thread_local AirCudaZeroCopyArena ar;
  unsigned max_edges = nb * 8u + (f->nswitch_cases ? f->nswitch_cases + 16u : 16u);
  size_t off_bytes = ((size_t)(nb + 1u) * 4u + 7u) & ~(size_t)7u;
  size_t to_bytes  = ((size_t)max_edges * 4u + 7u) & ~(size_t)7u;
  size_t set_bytes = (size_t)nb * nw * sizeof(uint64_t);
  size_t need = off_bytes + to_bytes + 4u * set_bytes + 16u;
  if (!air_cuda_arena_ensure(&ar, need)) return 0;

  uint8_t *hb = (uint8_t *)ar.h_ptr;
  AirCUdeviceptr db = ar.d_ptr;
  uint32_t *h_off = (uint32_t *)hb;
  uint32_t *h_to  = (uint32_t *)(hb + off_bytes);
  if (!air_cuda_build_csr(f, 0, h_off, h_to, max_edges)) return 0;

  size_t o_use  = off_bytes + to_bytes;
  size_t o_def  = o_use + set_bytes;
  size_t o_in   = o_def + set_bytes;
  size_t o_out  = o_in  + set_bytes;
  size_t o_conv = o_out + set_bytes;
  memcpy(hb + o_use, use, set_bytes);
  memcpy(hb + o_def, def, set_bytes);
  memcpy(hb + o_in,  in,  set_bytes);
  *(uint32_t *)(hb + o_conv) = 0u;

  AirCUdeviceptr d_off = db, d_to = db + off_bytes, d_use = db + o_use,
                 d_def = db + o_def, d_in = db + o_in, d_out = db + o_out,
                 d_conv = db + o_conv;
  uint32_t p_nb = nb, p_nw = nw, p_mp = max_passes;
  void *args[] = {&d_off, &d_to, &d_use, &d_def, &d_in, &d_out, &d_conv,
                  &p_nb, &p_nw, &p_mp};
  if (cuLaunchKernel(st->fn_slot_live, 1u, 1u, 1u, 256u, 1u, 1u, 0u, NULL, args, NULL) != 0 ||
      cuCtxSynchronize() != 0)
    return 0;
  memcpy(in,  hb + o_in,  set_bytes);
  memcpy(out, hb + o_out, set_bytes);
  *converged_out = (*(uint32_t *)(hb + o_conv) != 0u);
  return 1;
}

/* Mega-batch packed-CSR 100%-dynamic-__shared__-SRAM solver:
 * Packs up to 16,384 functions tightly with ZERO stride padding, chooses the exact
 * dynamic `sharedMemBytes` for the batch (allowing up to 16 concurrent CTAs/SM on
 * small functions and up to 96 KB/SM on giant 600-block functions!), and solves
 * ALL `bcnt` functions' backward liveness fixpoint + ACT + 256-var interference
 * matrix in ONE single GPU kernel launch with ZERO global reads in the fixpoint! */
static inline int air_cuda_coproc_batch_liveness_and_interference(
    unsigned bcnt, uint64_t (**interfs)[4], const AirFunction *const *fns,
    const AirAllocation *const *allocs, const unsigned *nchecks) {
  int mode = air_cuda_coproc_mode();
  if (!mode || bcnt < 1u || bcnt > 16384u) return 0;
  AirCudaState *st = air_cuda_state();
  if (!st || cuCtxSetCurrent(st->ctx) != 0) return 0;

  size_t tot_csr_u32 = 0, tot_uk_u64 = 0, tot_intf_u64 = 0, tot_succ_u64 = 0;
  unsigned max_smem = 64u, simt_smem = 64u;
  int all_2succ = 1;
  for (unsigned bi = 0; bi < bcnt; bi++) {
    const AirFunction *f = fns[bi];
    unsigned nb = f->nb, nv = nchecks[bi];
    if (nb < 2u || nb > 540u || nv < 2u || nv > 256u) return 0;
    if (mode == 1 && bcnt == 1u && nb * ((nv + 63u) >> 6) < 64u) return 0;
    unsigned est_ed = nb * 2u + (f->nswitch_cases ? f->nswitch_cases + 4u : 4u);
    for (unsigned k = 0; k < nb; k++) {
      AirExit ex = f->block[k].exit;
      if (ex == AIR_SWITCH || ex == AIR_JMPI) all_2succ = 0;
      if (ex == AIR_JMPI) est_ed += nb;
    }
    unsigned s1024_bytes = 168u * nb + 64u;
    if ((int)s1024_bytes > st->max_dyn_smem) all_2succ = 0;
    if (s1024_bytes > simt_smem) simt_smem = s1024_bytes;

    unsigned off_aligned = (nb + 2u) & ~1u;
    unsigned fn_smem = nb * 128u + (off_aligned + est_ed) * 4u + 16u;
    if (!all_2succ && (int)fn_smem > st->max_dyn_smem) return 0;
    if (fn_smem > max_smem) max_smem = fn_smem;
    tot_csr_u32  += (size_t)(nb + 1u) + est_ed;
    tot_succ_u64 += nb;
    tot_uk_u64   += (size_t)nb * 8u; /* use(nb*4) + kill(nb*4) */
    tot_intf_u64 += 256u * 4u;       /* 256x4 coalesced 1024-thread stride! */
  }

  static _Thread_local AirCudaZeroCopyArena bar;
  size_t sz_desc = ((size_t)bcnt * 32u + 15u) & ~(size_t)15u;
  size_t sz_edge = all_2succ ? (tot_succ_u64 * 8u)
                             : ((tot_csr_u32 * 4u + 15u) & ~(size_t)15u);
  size_t sz_uk   = tot_uk_u64 * 8u;
  size_t sz_intf = tot_intf_u64 * 8u;
  size_t sz_ok   = ((size_t)bcnt * 4u + 15u) & ~(size_t)15u;
  size_t need = sz_desc + sz_edge + sz_uk + sz_intf + sz_ok;
  if (!air_cuda_arena_ensure(&bar, need)) return 0;

  uint8_t *hb = (uint8_t *)bar.h_ptr;
  size_t o_edge = sz_desc;
  size_t o_uk   = o_edge + sz_edge;
  size_t o_intf = o_uk   + sz_uk;
  size_t o_ok   = o_intf + sz_intf;

  uint32_t *h_desc = (uint32_t *)hb;
  uint32_t *h_csr  = (uint32_t *)(hb + o_edge);
  uint64_t *h_succ = (uint64_t *)(hb + o_edge);
  uint64_t *h_uk   = (uint64_t *)(hb + o_uk);
  uint32_t *h_ok   = (uint32_t *)(hb + o_ok);
  memset(h_ok, 0, (size_t)bcnt * 4u);

  uint32_t cur_csr = 0, cur_succ = 0, cur_uk = 0, cur_intf = 0;
  unsigned actual_max_smem = all_2succ ? simt_smem : 64u;
  for (unsigned bi = 0; bi < bcnt; bi++) {
    const AirFunction *f = fns[bi];
    const AirAllocation *a = allocs ? allocs[bi] : NULL;
    unsigned nb = f->nb, nv = nchecks[bi], nw = (nv + 63u) >> 6;
    uint32_t *d = h_desc + (size_t)bi * 8u;

    if (all_2succ) {
      /* Fixed 2-successor branchless SIMT encoding (sentinel = nb -> zero row!). */
      uint64_t *sp = h_succ + cur_succ;
      for (unsigned k = 0; k < nb; k++) {
        const AirBlock *b = &f->block[k];
        uint32_t s0 = nb, s1 = nb;
        if (b->exit == AIR_NEXT) {
          if (k + 1u < nb) s0 = k + 1u;
        } else if (b->exit == AIR_JMP) {
          if (b->target < nb) s0 = b->target;
        } else if (b->exit == AIR_JNZ) {
          if (b->target < nb) s0 = b->target;
          unsigned ft = air_jnz_false(b, k);
          if (ft < nb) s1 = ft;
        }
        sp[k] = (uint64_t)s0 | ((uint64_t)s1 << 32);
      }
      d[0] = nb; d[1] = nv; d[2] = (nb >> 1) + 4u; d[3] = 0u;
      d[4] = cur_succ; d[5] = cur_uk; d[6] = cur_intf; d[7] = 0u;
      cur_succ += nb;
    } else {
      uint32_t off_idx = cur_csr;
      uint32_t to_idx  = cur_csr + nb + 1u;
      unsigned max_ed  = (unsigned)(tot_csr_u32 - to_idx);
      if (!air_cuda_build_csr(f, 1, h_csr + off_idx, h_csr + to_idx, max_ed))
        return 0;
      uint32_t ned = h_csr[off_idx + nb];
      cur_csr = to_idx + ned;
      unsigned off_aligned = (nb + 2u) & ~1u;
      unsigned fn_smem = nb * 128u + (off_aligned + ned) * 4u + 16u;
      if (fn_smem > actual_max_smem) actual_max_smem = fn_smem;
      d[0] = nb; d[1] = nv; d[2] = nw; d[3] = ned;
      d[4] = off_idx; d[5] = to_idx; d[6] = cur_uk; d[7] = cur_intf;
    }

    uint64_t *f_use  = h_uk + cur_uk;
    uint64_t *f_kill = f_use + (size_t)nb * 4u;
    memset(f_use, 0, (size_t)nb * 64u);
    for (unsigned k = 0; k < nb; k++) {
      const AirBlock *b = &f->block[k];
      uint64_t *uk = f_use + (size_t)k * 4u, *kk = f_kill + (size_t)k * 4u;
      for (unsigned i = b->start; i < b->end; i++) {
        if (a && a->last && !a->last[i]) continue;
        const AirValue *v = &f->v[i];
        if ((v->op == AIR_VGET || v->op == AIR_VSET) && v->imm < nv) {
          unsigned w = (unsigned)v->imm >> 6, bit = (unsigned)v->imm & 63u;
          uint64_t m = UINT64_C(1) << bit;
          if (v->op == AIR_VGET) { if (!(kk[w] & m)) uk[w] |= m; }
          else kk[w] |= m;
        }
      }
    }
    cur_uk   += nb * 8u;
    cur_intf += all_2succ ? (256u * 4u) : (nv * 4u);
  }

  static _Thread_local AirCUdeviceptr vram_ptr;
  static _Thread_local size_t vram_cap;
  AirCUdeviceptr db = bar.d_ptr;
  int use_vram = 0;
  if (cuMemAlloc_v2 && cuMemcpyHtoD_v2 && cuMemcpyDtoH_v2) {
    if (vram_cap < need) {
      AirCUdeviceptr np = 0;
      size_t nsz = (need + 65535u) & ~(size_t)65535u;
      if (cuMemAlloc_v2(&np, nsz) == 0) {
        if (vram_ptr && cuMemFree_v2) cuMemFree_v2(vram_ptr);
        vram_ptr = np;
        vram_cap = nsz;
      }
    }
    size_t edge_used = all_2succ ? ((size_t)cur_succ * 8u) : ((size_t)cur_csr * 4u);
    if (vram_cap >= need &&
        cuMemcpyHtoD_v2(vram_ptr, hb, sz_desc + edge_used) == 0 &&
        cuMemcpyHtoD_v2(vram_ptr + o_uk, hb + o_uk, (size_t)cur_uk * 8u) == 0 &&
        cuMemcpyHtoD_v2(vram_ptr + o_ok, hb + o_ok, (size_t)bcnt * 4u) == 0) {
      db = vram_ptr;
      use_vram = 1;
    }
  }
  AirCUdeviceptr d_desc = db, d_edge = db + o_edge, d_uk = db + o_uk,
                 d_intf = db + o_intf, d_ok = db + o_ok;
  void *args[] = {&d_desc, &d_edge, &d_uk, &d_intf, &d_ok};
  AirCUfunction kfn = all_2succ ? st->fn_simt1024 : st->fn_mega_batch;
  unsigned nthreads = all_2succ ? 1024u : 256u;
  if (cuLaunchKernel(kfn, bcnt, 1u, 1u, nthreads, 1u, 1u,
                     actual_max_smem, NULL, args, NULL) != 0 ||
      cuCtxSynchronize() != 0)
    return 0;
  if (use_vram) {
    if (cuMemcpyDtoH_v2(hb + o_intf, vram_ptr + o_intf,
                        (size_t)cur_intf * 8u) != 0 ||
        cuMemcpyDtoH_v2(hb + o_ok, vram_ptr + o_ok, (size_t)bcnt * 4u) != 0)
      return 0;
  }

  for (unsigned bi = 0; bi < bcnt; bi++)
    if (!h_ok[bi]) return 0;

  const uint64_t *h_intf = (const uint64_t *)(hb + o_intf);
  uint32_t rd_intf = 0;
  for (unsigned bi = 0; bi < bcnt; bi++) {
    unsigned nv = nchecks[bi];
    memcpy(interfs[bi], h_intf + rd_intf, (size_t)nv * 32u);
    rd_intf += all_2succ ? (256u * 4u) : (nv * 4u);
  }
  return 1;
}

static inline int air_cuda_coproc_liveness_and_interference(
    uint64_t (*interf)[4], const AirFunction *f, const AirAllocation *a,
    unsigned ncheck) {
  uint64_t (*interfs[1])[4] = {interf};
  const AirFunction *fns[1] = {f};
  const AirAllocation *allocs[1] = {a};
  unsigned nchecks[1] = {ncheck};
  return air_cuda_coproc_batch_liveness_and_interference(1u, interfs, fns, allocs, nchecks);
}

static inline int air_cuda_coproc_csr_fixpoint(
    unsigned nb, unsigned nw, unsigned max_passes,
    const uint32_t *csr_off, const uint32_t *csr_to,
    const uint64_t *gen, const uint64_t *kill,
    uint64_t *in, uint64_t *out, int *converged_out) {
  int mode = air_cuda_coproc_mode();
  if (!mode || nb < 2u || nb > 1024u || !nw || nw > 16u || nb * nw > 2048u)
    return 0;
  if (mode == 1 && nb * nw < 64u) return 0;
  AirCudaState *st = air_cuda_state();
  if (!st || cuCtxSetCurrent(st->ctx) != 0) return 0;

  static _Thread_local AirCudaZeroCopyArena car;
  unsigned ned = csr_off[nb];
  size_t off_bytes = ((size_t)(nb + 1u) * 4u + 7u) & ~(size_t)7u;
  size_t to_bytes  = ((size_t)(ned ? ned : 1u) * 4u + 7u) & ~(size_t)7u;
  size_t set_bytes = (size_t)nb * nw * sizeof(uint64_t);
  size_t need = off_bytes + to_bytes + 4u * set_bytes + 16u;
  if (!air_cuda_arena_ensure(&car, need)) return 0;

  uint8_t *hb = (uint8_t *)car.h_ptr;
  AirCUdeviceptr db = car.d_ptr;
  memcpy(hb, csr_off, (size_t)(nb + 1u) * 4u);
  if (ned) memcpy(hb + off_bytes, csr_to, (size_t)ned * 4u);
  size_t o_use  = off_bytes + to_bytes;
  size_t o_def  = o_use + set_bytes;
  size_t o_in   = o_def + set_bytes;
  size_t o_out  = o_in  + set_bytes;
  size_t o_conv = o_out + set_bytes;
  memcpy(hb + o_use, gen,  set_bytes);
  memcpy(hb + o_def, kill, set_bytes);
  memcpy(hb + o_in,  in,   set_bytes);
  *(uint32_t *)(hb + o_conv) = 0u;

  AirCUdeviceptr d_off = db, d_to = db + off_bytes, d_use = db + o_use,
                 d_def = db + o_def, d_in = db + o_in, d_out = db + o_out,
                 d_conv = db + o_conv;
  uint32_t p_nb = nb, p_nw = nw, p_mp = max_passes;
  void *args[] = {&d_off, &d_to, &d_use, &d_def, &d_in, &d_out, &d_conv,
                  &p_nb, &p_nw, &p_mp};
  if (cuLaunchKernel(st->fn_slot_live, 1u, 1u, 1u, 256u, 1u, 1u, 0u, NULL, args, NULL) != 0 ||
      cuCtxSynchronize() != 0)
    return 0;
  memcpy(in,  hb + o_in,  set_bytes);
  memcpy(out, hb + o_out, set_bytes);
  *converged_out = (*(uint32_t *)(hb + o_conv) != 0u);
  return 1;
}

static inline int air_cuda_coproc_available(void) {
  return air_cuda_state() != NULL;
}
#else
static inline void air_cuda_coproc_set_mode(int m) { (void)m; }
static inline int air_cuda_coproc_mode(void) { return 0; }
static inline int air_cuda_coproc_available(void) { return 0; }
#endif
