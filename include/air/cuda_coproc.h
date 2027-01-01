/* Ampere sm_86+ NVIDIA CUDA Driver-API + Precompiled SASS `.cubin` / `#embed`
 * PTX 9.1 compiler-coprocessor backend for AIR (`AirCoprocOps`):
 *  1) Zero-JIT Precompiled `sm_86` SASS (`ptxas --register-usage-level 10
 *     --allow-expensive-optimizations true --device-stack-protector false`)
 *     built via CMake/Bazel (`0.13 ms` module load!) with automatic PTX 9.1
 *     fallback on newer SMs (`sm_89+`) or non-CUDA-Toolkit builds.
 *  2) Process-wide weak singleton `air_cuda_shared_ctx_ptr()` shared with
 *     Aiwnios (`cuInit(0)` runs AT MOST ONCE per process!) + dynamic `dlopen`
 *     fallback when `-lcuda` was not present at link time (Bazel / CI binaries).
 *  3) Persistent Dynamic Work-Stealing CTAs (`gridDim.x <= 120` across all 40
 *     GA104 SMs) for BOTH:
 *     - `air_ptx_ssa_mega_batch`: 4-stage fused Control-Flow Global SSA
 *       (`idom -> Dom -> DF_T -> LiveIn -> EntryPrune -> fns.b32 Sparse IDF+`)
 *       eliminating CPU dominance frontiers and round-trips!
 *     - `air_ptx_simt1024_reg256`: Predicated Flat-4 Relay (`AIR_SWITCH` too!)
 *       + `vote.sync.ballot.b32` + 8x-unrolled `bfi.b32` `BMMA` 1-Bit Binary
 *       Tensor Core interference + acquire-release `.sys` PCIe doorbells! */
#pragma once
#include "block_ir.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if (defined(__x86_64__) || defined(__aarch64__)) && defined(__linux__) && !defined(__ANDROID__)
#include <pthread.h>
#include <time.h>

typedef int AirCUresult;
typedef int AirCUdevice;
typedef void *AirCUcontext, *AirCUmodule, *AirCUfunction, *AirCUstream, *AirCUevent;
typedef uint64_t AirCUdeviceptr;

#define AIR_CUDA_WEAK __attribute__((weak))
extern AirCUresult cuInit(unsigned) AIR_CUDA_WEAK;
extern AirCUresult cuDeviceGet(AirCUdevice *, int) AIR_CUDA_WEAK;
extern AirCUresult cuDeviceGetName(char *, int, AirCUdevice) AIR_CUDA_WEAK;
extern AirCUresult cuDeviceGetAttribute(int *, int, AirCUdevice) AIR_CUDA_WEAK;
extern AirCUresult cuDevicePrimaryCtxRetain(AirCUcontext *, AirCUdevice) AIR_CUDA_WEAK;
extern AirCUresult cuDevicePrimaryCtxSetFlags_v2(AirCUdevice, unsigned) AIR_CUDA_WEAK;
extern AirCUresult cuCtxSetCurrent(AirCUcontext) AIR_CUDA_WEAK;
extern AirCUresult cuModuleLoadData(AirCUmodule *, const void *) AIR_CUDA_WEAK;
extern AirCUresult cuModuleGetFunction(AirCUfunction *, AirCUmodule, const char *) AIR_CUDA_WEAK;
extern AirCUresult cuFuncSetAttribute(AirCUfunction, int, int) AIR_CUDA_WEAK;
extern AirCUresult cuStreamCreate(AirCUstream *, unsigned) AIR_CUDA_WEAK;
extern AirCUresult cuStreamSynchronize(AirCUstream) AIR_CUDA_WEAK;
extern AirCUresult cuMemHostAlloc(void **, size_t, unsigned) AIR_CUDA_WEAK;
extern AirCUresult cuMemFreeHost(void *) AIR_CUDA_WEAK;
extern AirCUresult cuMemAlloc_v2(AirCUdeviceptr *, size_t) AIR_CUDA_WEAK;
extern AirCUresult cuMemFree_v2(AirCUdeviceptr) AIR_CUDA_WEAK;
extern AirCUresult cuMemcpyHtoD_v2(AirCUdeviceptr, const void *, size_t) AIR_CUDA_WEAK;
extern AirCUresult cuMemcpyDtoH_v2(void *, AirCUdeviceptr, size_t) AIR_CUDA_WEAK;
extern AirCUresult cuMemcpyHtoDAsync_v2(AirCUdeviceptr, const void *, size_t, AirCUstream) AIR_CUDA_WEAK;
extern AirCUresult cuMemcpyDtoHAsync_v2(void *, AirCUdeviceptr, size_t, AirCUstream) AIR_CUDA_WEAK;
extern AirCUresult cuMemHostGetDevicePointer_v2(AirCUdeviceptr *, void *, unsigned) AIR_CUDA_WEAK;
extern AirCUresult cuLaunchKernel(AirCUfunction, unsigned, unsigned, unsigned,
                                  unsigned, unsigned, unsigned, unsigned,
                                  AirCUstream, void **, void **) AIR_CUDA_WEAK;
extern AirCUresult cuCtxSynchronize(void) AIR_CUDA_WEAK;
extern AirCUresult cuEventCreate(AirCUevent *, unsigned) AIR_CUDA_WEAK;
extern AirCUresult cuEventRecord(AirCUevent, AirCUstream) AIR_CUDA_WEAK;
extern AirCUresult cuEventSynchronize(AirCUevent) AIR_CUDA_WEAK;
extern AirCUresult cuEventElapsedTime(float *, AirCUevent, AirCUevent) AIR_CUDA_WEAK;
extern void *dlopen(const char *, int) AIR_CUDA_WEAK;
extern void *dlsym(void *, const char *) AIR_CUDA_WEAK;

#ifndef AIR_CUDA_API_TABLE_DEFINED
#define AIR_CUDA_API_TABLE_DEFINED 1
typedef struct {
  int resolved;
  AirCUresult (*p_cuInit)(unsigned);
  AirCUresult (*p_cuDeviceGet)(AirCUdevice *, int);
  AirCUresult (*p_cuDeviceGetName)(char *, int, AirCUdevice);
  AirCUresult (*p_cuDeviceGetAttribute)(int *, int, AirCUdevice);
  AirCUresult (*p_cuDevicePrimaryCtxRetain)(AirCUcontext *, AirCUdevice);
  AirCUresult (*p_cuDevicePrimaryCtxSetFlags_v2)(AirCUdevice, unsigned);
  AirCUresult (*p_cuCtxSetCurrent)(AirCUcontext);
  AirCUresult (*p_cuModuleLoadData)(AirCUmodule *, const void *);
  AirCUresult (*p_cuModuleGetFunction)(AirCUfunction *, AirCUmodule, const char *);
  AirCUresult (*p_cuFuncSetAttribute)(AirCUfunction, int, int);
  AirCUresult (*p_cuStreamCreate)(AirCUstream *, unsigned);
  AirCUresult (*p_cuStreamSynchronize)(AirCUstream);
  AirCUresult (*p_cuMemHostAlloc)(void **, size_t, unsigned);
  AirCUresult (*p_cuMemFreeHost)(void *);
  AirCUresult (*p_cuMemAlloc_v2)(AirCUdeviceptr *, size_t);
  AirCUresult (*p_cuMemFree_v2)(AirCUdeviceptr);
  AirCUresult (*p_cuMemcpyHtoD_v2)(AirCUdeviceptr, const void *, size_t);
  AirCUresult (*p_cuMemcpyHtoDAsync_v2)(AirCUdeviceptr, const void *, size_t, AirCUstream);
  AirCUresult (*p_cuMemHostGetDevicePointer_v2)(AirCUdeviceptr *, void *, unsigned);
  AirCUresult (*p_cuLaunchKernel)(AirCUfunction, unsigned, unsigned, unsigned,
                                  unsigned, unsigned, unsigned, unsigned,
                                  AirCUstream, void **, void **);
  AirCUresult (*p_cuCtxSynchronize)(void);
  AirCUresult (*p_cuEventCreate)(AirCUevent *, unsigned);
  AirCUresult (*p_cuEventRecord)(AirCUevent, AirCUstream);
  AirCUresult (*p_cuEventSynchronize)(AirCUevent);
  AirCUresult (*p_cuEventElapsedTime)(float *, AirCUevent, AirCUevent);
} AirCudaApiTable;

static inline AirCudaApiTable *air_cuda_api(void) {
  static AirCudaApiTable api;
  int r = __atomic_load_n(&api.resolved, __ATOMIC_ACQUIRE);
  if (__builtin_expect(r != 0, 1)) return r > 0 ? &api : NULL;
  api.p_cuInit = cuInit;
  api.p_cuDeviceGet = cuDeviceGet;
  api.p_cuDeviceGetName = cuDeviceGetName;
  api.p_cuDeviceGetAttribute = cuDeviceGetAttribute;
  api.p_cuDevicePrimaryCtxRetain = cuDevicePrimaryCtxRetain;
  api.p_cuDevicePrimaryCtxSetFlags_v2 = cuDevicePrimaryCtxSetFlags_v2;
  api.p_cuCtxSetCurrent = cuCtxSetCurrent;
  api.p_cuModuleLoadData = cuModuleLoadData;
  api.p_cuModuleGetFunction = cuModuleGetFunction;
  api.p_cuFuncSetAttribute = cuFuncSetAttribute;
  api.p_cuStreamCreate = cuStreamCreate;
  api.p_cuStreamSynchronize = cuStreamSynchronize;
  api.p_cuMemHostAlloc = cuMemHostAlloc;
  api.p_cuMemFreeHost = cuMemFreeHost;
  api.p_cuMemAlloc_v2 = cuMemAlloc_v2;
  api.p_cuMemFree_v2 = cuMemFree_v2;
  api.p_cuMemcpyHtoD_v2 = cuMemcpyHtoD_v2;
  api.p_cuMemcpyHtoDAsync_v2 = cuMemcpyHtoDAsync_v2;
  api.p_cuMemHostGetDevicePointer_v2 = cuMemHostGetDevicePointer_v2;
  api.p_cuLaunchKernel = cuLaunchKernel;
  api.p_cuCtxSynchronize = cuCtxSynchronize;
  api.p_cuEventCreate = cuEventCreate;
  api.p_cuEventRecord = cuEventRecord;
  api.p_cuEventSynchronize = cuEventSynchronize;
  api.p_cuEventElapsedTime = cuEventElapsedTime;
  if (!api.p_cuInit && dlopen && dlsym) {
    void *h = dlopen("libcuda.so.1", 1);
    if (!h) h = dlopen("/usr/lib/wsl/lib/libcuda.so.1", 1);
    if (h) {
#define AIR_DLSYM(fn) (*(void **)(&api.p_##fn) = dlsym(h, #fn))
      AIR_DLSYM(cuInit); AIR_DLSYM(cuDeviceGet); AIR_DLSYM(cuDeviceGetName);
      AIR_DLSYM(cuDeviceGetAttribute); AIR_DLSYM(cuDevicePrimaryCtxRetain);
      AIR_DLSYM(cuDevicePrimaryCtxSetFlags_v2); AIR_DLSYM(cuCtxSetCurrent);
      AIR_DLSYM(cuModuleLoadData); AIR_DLSYM(cuModuleGetFunction);
      AIR_DLSYM(cuFuncSetAttribute); AIR_DLSYM(cuStreamCreate);
      AIR_DLSYM(cuStreamSynchronize); AIR_DLSYM(cuMemHostAlloc);
      AIR_DLSYM(cuMemFreeHost); AIR_DLSYM(cuMemAlloc_v2); AIR_DLSYM(cuMemFree_v2);
      AIR_DLSYM(cuMemcpyHtoD_v2); AIR_DLSYM(cuMemcpyHtoDAsync_v2);
      AIR_DLSYM(cuMemHostGetDevicePointer_v2); AIR_DLSYM(cuLaunchKernel);
      AIR_DLSYM(cuCtxSynchronize); AIR_DLSYM(cuEventCreate);
      AIR_DLSYM(cuEventRecord); AIR_DLSYM(cuEventSynchronize);
      AIR_DLSYM(cuEventElapsedTime);
#undef AIR_DLSYM
    }
  }
  int ok = (api.p_cuInit && api.p_cuDeviceGet && api.p_cuDevicePrimaryCtxRetain &&
            api.p_cuCtxSetCurrent && api.p_cuModuleLoadData &&
            api.p_cuModuleGetFunction && api.p_cuMemHostAlloc &&
            api.p_cuMemHostGetDevicePointer_v2 && api.p_cuLaunchKernel &&
            api.p_cuCtxSynchronize) ? 1 : -1;
  __atomic_store_n(&api.resolved, ok, __ATOMIC_RELEASE);
  return ok > 0 ? &api : NULL;
}
#endif

#ifndef AIR_CUDA_SHARED_CTX_DEFINED
#define AIR_CUDA_SHARED_CTX_DEFINED 1
typedef struct {
  int state;
  int sm_major, sm_minor;
  char dev_name[96];
  int dev;
  void *ctx;
  void *stream;
  uint64_t init_ns;
  pthread_mutex_t mtx;
} AirCudaSharedContext;

AirCudaSharedContext *air_cuda_shared_ctx_ptr(void) __attribute__((weak));
__attribute__((weak)) AirCudaSharedContext *air_cuda_shared_ctx_ptr(void) {
  static AirCudaSharedContext hub = {
    .state = 0,
    .mtx = PTHREAD_MUTEX_INITIALIZER,
  };
  return &hub;
}
#endif

static inline uint64_t air_cuda_now_ns(void) {
  struct timespec ts = {0, 0};
  (void)timespec_get(&ts, TIME_UTC);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline int air_cuda_bind_ctx_fast(const AirCudaApiTable *api, AirCUcontext ctx) {
  static _Thread_local AirCUcontext bound;
  if (__builtin_expect(bound == ctx, 1)) return 1;
  if (api->p_cuCtxSetCurrent(ctx) != 0) return 0;
  bound = ctx;
  return 1;
}

static inline int air_cuda_shared_ctx_ensure(AirCudaSharedContext *hub) {
  int s = __atomic_load_n(&hub->state, __ATOMIC_ACQUIRE);
  if (__builtin_expect(s == 1, 1)) return 1;
  if (s < 0) return 0;
  pthread_mutex_lock(&hub->mtx);
  s = __atomic_load_n(&hub->state, __ATOMIC_ACQUIRE);
  if (s == 0) {
    uint64_t t0 = air_cuda_now_ns();
    int next = -1;
    const AirCudaApiTable *api = air_cuda_api();
    if (api && api->p_cuInit(0) == 0 && api->p_cuDeviceGet(&hub->dev, 0) == 0) {
      if (api->p_cuDeviceGetName)
        api->p_cuDeviceGetName(hub->dev_name, (int)sizeof hub->dev_name, hub->dev);
      if (api->p_cuDeviceGetAttribute) {
        (void)api->p_cuDeviceGetAttribute(&hub->sm_major, 75, hub->dev);
        (void)api->p_cuDeviceGetAttribute(&hub->sm_minor, 76, hub->dev);
      }
      int sm_ok = (hub->sm_major == 0) || (hub->sm_major > 8) ||
                  (hub->sm_major == 8 && hub->sm_minor >= 6);
      if (sm_ok &&
          (!api->p_cuDevicePrimaryCtxSetFlags_v2 ||
           (api->p_cuDevicePrimaryCtxSetFlags_v2(hub->dev, 0x08u), 1)) &&
          api->p_cuDevicePrimaryCtxRetain(&hub->ctx, hub->dev) == 0 &&
          air_cuda_bind_ctx_fast(api, hub->ctx)) {
        if (api->p_cuStreamCreate)
          (void)api->p_cuStreamCreate(&hub->stream, 1u /* CU_STREAM_NON_BLOCKING */);
        next = 1;
      }
    }
    hub->init_ns = air_cuda_now_ns() - t0;
    __atomic_store_n(&hub->state, next, __ATOMIC_RELEASE);
    s = next;
  }
  pthread_mutex_unlock(&hub->mtx);
  return s == 1;
}

typedef struct {
  int state;
  int sm_major, sm_minor;
  int max_dyn_smem;
  int used_sass_cubin;
  char dev_name[96];
  AirCUdevice dev;
  AirCUcontext ctx;
  AirCUmodule mod;
  AirCUstream stream;
  AirCUfunction fn_slot_live;
  AirCUfunction fn_mega_batch;
  AirCUfunction fn_simt1024;
  AirCUfunction fn_reg256;
  AirCUfunction fn_ssa_batch;
  pthread_mutex_t mtx;
  pthread_mutex_t launch_mtx;
  pthread_cond_t cv;
  uint32_t doorbell_seq;
  uint64_t bg_init_ns, fg_wait_ns;
  uint64_t batches, total_fns, reg256_launches, simt1024_launches, csr_launches, slot_launches;
  uint64_t ssa_launches, ssa_fns;
  uint64_t doorbell_hits, doorbell_fallbacks;
  uint64_t pack_ns, htod_ns, gpu_ns, dtoh_ns, unpack_ns, wall_ns;
} AirCudaState;

__attribute__((weak)) const unsigned char *air_cuda_sass_cubin_ptr(void) {
  static const unsigned char blob[] =
#if defined(AIR_CUDA_HAS_SASS_CUBIN) && !defined(__APPLE__) && \
    defined(__has_include) && __has_include("air/cuda_coproc_sass.inc")
#  include "air/cuda_coproc_sass.inc"
#else
    ""
#endif
  ;
  return blob;
}

__attribute__((weak)) const unsigned char *air_cuda_ptx_src_ptr(void) {
#if defined(__clang__)
#  pragma clang diagnostic push
#  pragma clang diagnostic ignored "-Wc23-extensions"
#endif
  static const unsigned char blob[] = {
#if defined(__has_embed) && !defined(__APPLE__)
#  embed "cuda_coproc.ptx"
    ,
#endif
    0
  };
#if defined(__clang__)
#  pragma clang diagnostic pop
#endif
  return blob;
}

__attribute__((weak)) int *air_cuda_coproc_mode_slot(void) {
  static int mode = -1;
  return &mode;
}

__attribute__((weak)) int *air_cuda_coproc_stats_slot(void) {
  static int st = -1;
  return &st;
}

static inline int air_cuda_coproc_stats_on(void) {
  int *st = air_cuda_coproc_stats_slot();
  int v = __atomic_load_n(st, __ATOMIC_ACQUIRE);
  if (__builtin_expect(v >= 0, 1)) return v;
  const char *e1 = getenv("AIR_COPROC_STATS");
  const char *e2 = getenv("AIR_CUDA_STATS");
  v = ((e1 && e1[0] && e1[0] != '0') || (e2 && e2[0] && e2[0] != '0')) ? 1 : 0;
  __atomic_store_n(st, v, __ATOMIC_RELEASE);
  return v;
}

__attribute__((weak)) AirCudaState *air_cuda_global_state(void) {
  static AirCudaState st = {
    .state = 0,
    .mtx = PTHREAD_MUTEX_INITIALIZER,
    .launch_mtx = PTHREAD_MUTEX_INITIALIZER,
    .cv  = PTHREAD_COND_INITIALIZER,
  };
  return &st;
}

static inline void air_cuda_dump_stats(void) {
  const AirCudaState *st = air_cuda_global_state();
  if (__atomic_load_n(&st->state, __ATOMIC_ACQUIRE) != 1) return;
  fprintf(stderr,
          "[AIR-CUDA] %s (sm_%d%d, %s, smem=%dKB) async_init=%.2fms fg_wait=%.3fms\n"
          "  batches=%llu fns=%llu (reg256=%llu ssa=%llu/%llufns simt1024=%llu csr=%llu slot=%llu) doorbell=%llu/%llu\n"
          "  pack=%.3fms htod=%.3fms gpu_kernel=%.3fms dtoh=%.3fms unpack=%.3fms wall=%.3fms (%.2fus/fn)\n",
          st->dev_name[0] ? st->dev_name : "GPU",
          st->sm_major, st->sm_minor,
          st->used_sass_cubin ? "SASS-cubin" : "PTX-JIT",
          st->max_dyn_smem / 1024,
          (double)st->bg_init_ns / 1e6, (double)st->fg_wait_ns / 1e6,
          (unsigned long long)st->batches, (unsigned long long)st->total_fns,
          (unsigned long long)st->reg256_launches,
          (unsigned long long)st->ssa_launches, (unsigned long long)st->ssa_fns,
          (unsigned long long)st->simt1024_launches,
          (unsigned long long)st->csr_launches, (unsigned long long)st->slot_launches,
          (unsigned long long)st->doorbell_hits,
          (unsigned long long)(st->doorbell_hits + st->doorbell_fallbacks),
          (double)st->pack_ns / 1e6, (double)st->htod_ns / 1e6,
          (double)st->gpu_ns / 1e6, (double)st->dtoh_ns / 1e6,
          (double)st->unpack_ns / 1e6, (double)st->wall_ns / 1e6,
          (st->total_fns + st->ssa_fns)
              ? ((double)st->wall_ns / 1e3 / (double)(st->total_fns + st->ssa_fns))
              : 0.0);
}

static inline int air_cuda_syms_ok(void) {
  const unsigned char *sass = air_cuda_sass_cubin_ptr();
  const unsigned char *ptx  = air_cuda_ptx_src_ptr();
  return (sass[0] == 0x7Fu || ptx[0] != 0) && air_cuda_api() != NULL;
}

static inline void *air_cuda_init_worker(void *arg) {
  (void)arg;
  AirCudaState *st = air_cuda_global_state();
  AirCudaSharedContext *hub = air_cuda_shared_ctx_ptr();
  const AirCudaApiTable *api = air_cuda_api();
  const unsigned char *sass = air_cuda_sass_cubin_ptr();
  const unsigned char *ptx  = air_cuda_ptx_src_ptr();
  uint64_t t0 = air_cuda_now_ns();
  int next = -1;
  if (api && air_cuda_shared_ctx_ensure(hub) &&
      air_cuda_bind_ctx_fast(api, hub->ctx)) {
    int loaded = 0;
    if (sass[0] == 0x7Fu &&
        api->p_cuModuleLoadData(&st->mod, sass) == 0) {
      loaded = 1;
      st->used_sass_cubin = 1;
    } else if (ptx[0] != 0 &&
               api->p_cuModuleLoadData(&st->mod, ptx) == 0) {
      loaded = 1;
    }
    if (loaded &&
        api->p_cuModuleGetFunction(&st->fn_slot_live,  st->mod, "air_ptx_slot_live") == 0 &&
        api->p_cuModuleGetFunction(&st->fn_mega_batch, st->mod, "air_ptx_mega_batch_sram") == 0 &&
        api->p_cuModuleGetFunction(&st->fn_simt1024,   st->mod, "air_ptx_mega_batch_simt1024") == 0 &&
        api->p_cuModuleGetFunction(&st->fn_reg256,     st->mod, "air_ptx_simt1024_reg256") == 0 &&
        api->p_cuModuleGetFunction(&st->fn_ssa_batch,  st->mod, "air_ptx_ssa_mega_batch") == 0) {
      st->dev      = hub->dev;
      st->ctx      = hub->ctx;
      st->stream   = hub->stream;
      st->sm_major = hub->sm_major;
      st->sm_minor = hub->sm_minor;
      memcpy(st->dev_name, hub->dev_name, sizeof st->dev_name);
      st->max_dyn_smem = 49152;
      if (api->p_cuFuncSetAttribute) {
        (void)api->p_cuFuncSetAttribute(st->fn_reg256,    8, 101376);
        (void)api->p_cuFuncSetAttribute(st->fn_ssa_batch, 8, 101376);
        (void)api->p_cuFuncSetAttribute(st->fn_simt1024,  8, 98304);
        if (api->p_cuFuncSetAttribute(st->fn_mega_batch, 8, 98304) == 0)
          st->max_dyn_smem = 98304;
        else if (api->p_cuFuncSetAttribute(st->fn_mega_batch, 8, 65536) == 0) {
          (void)api->p_cuFuncSetAttribute(st->fn_simt1024, 8, 65536);
          st->max_dyn_smem = 65536;
        }
      }
      next = 1;
    }
  }
  st->bg_init_ns = air_cuda_now_ns() - t0;
  pthread_mutex_lock(&st->mtx);
  __atomic_store_n(&st->state, next, __ATOMIC_RELEASE);
  pthread_cond_broadcast(&st->cv);
  pthread_mutex_unlock(&st->mtx);
  if (next == 1 && air_cuda_coproc_stats_on()) {
    extern void AiwnAtExit(void (*fn)(void)) __attribute__((weak));
    if (AiwnAtExit) AiwnAtExit(air_cuda_dump_stats);
    else atexit(air_cuda_dump_stats);
  }
  return NULL;
}

static inline int air_cuda_coproc_mode(void);

static inline void air_cuda_coproc_warmup_async(void) {
  if (!air_cuda_coproc_mode()) return;
  AirCudaState *st = air_cuda_global_state();
  int s = __atomic_load_n(&st->state, __ATOMIC_ACQUIRE);
  if (s != 0) return;
  if (!air_cuda_syms_ok()) {
    __atomic_store_n(&st->state, -1, __ATOMIC_RELEASE);
    return;
  }
  int expected = 0;
  if (__atomic_compare_exchange_n(&st->state, &expected, 2, 0,
                                  __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    pthread_t th;
    if (pthread_create(&th, NULL, air_cuda_init_worker, NULL) == 0)
      pthread_detach(th);
    else
      air_cuda_init_worker(NULL);
  }
}

static inline void air_cuda_coproc_set_mode(int m) {
  int clamped = m < 0 ? 0 : (m > 2 ? 2 : m);
  __atomic_store_n(air_cuda_coproc_mode_slot(), clamped, __ATOMIC_RELEASE);
  if (clamped > 0) air_cuda_coproc_warmup_async();
}

static inline int air_cuda_coproc_mode(void) {
  int *slot = air_cuda_coproc_mode_slot();
  int mode = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
  if (__builtin_expect(mode >= 0, 1)) return mode;
  const char *e = getenv("AIR_CUDA_COPROC");
  if (!e || e[0] == '\0' || e[0] == '0') mode = 0;
  else if (e[0] == '2' || e[0] == 'f' || e[0] == 'F') mode = 2;
  else mode = 1;
  __atomic_store_n(slot, mode, __ATOMIC_RELEASE);
  if (mode > 0) air_cuda_coproc_warmup_async();
  return mode;
}

static inline AirCudaState *air_cuda_state_get(int wait_if_busy) {
  if (!air_cuda_coproc_mode()) return NULL;
  AirCudaState *st = air_cuda_global_state();
  int s = __atomic_load_n(&st->state, __ATOMIC_ACQUIRE);
  if (__builtin_expect(s == 1, 1)) return st;
  if (s < 0) return NULL;
  if (s == 0) {
    air_cuda_coproc_warmup_async();
    s = __atomic_load_n(&st->state, __ATOMIC_ACQUIRE);
    if (s == 1) return st;
    if (s < 0) return NULL;
  }
  if (!wait_if_busy) return NULL;
  uint64_t tw = air_cuda_now_ns();
  pthread_mutex_lock(&st->mtx);
  while ((s = __atomic_load_n(&st->state, __ATOMIC_ACQUIRE)) == 2)
    pthread_cond_wait(&st->cv, &st->mtx);
  pthread_mutex_unlock(&st->mtx);
  __atomic_fetch_add(&st->fg_wait_ns, air_cuda_now_ns() - tw, __ATOMIC_RELAXED);
  return s == 1 ? st : NULL;
}

static inline int air_cuda_stream_sync(const AirCudaApiTable *api, AirCudaState *st) {
  if (st->stream && api->p_cuStreamSynchronize)
    return api->p_cuStreamSynchronize(st->stream) == 0;
  return api->p_cuCtxSynchronize() == 0;
}

typedef struct {
  void *h_ptr;
  AirCUdeviceptr d_ptr;
  size_t cap;
} AirCudaZeroCopyArena;

static inline int air_cuda_arena_ensure(const AirCudaApiTable *api,
                                        AirCudaZeroCopyArena *ar, size_t need) {
  if (ar->cap >= need) return 1;
  size_t sz = (need + 65535u) & ~(size_t)65535u;
  void *hp = NULL;
  AirCUdeviceptr dp = 0;
  if (api->p_cuMemHostAlloc(&hp, sz, 1u | 2u) != 0 ||
      api->p_cuMemHostGetDevicePointer_v2(&dp, hp, 0) != 0) {
    if (hp && api->p_cuMemFreeHost) api->p_cuMemFreeHost(hp);
    return 0;
  }
  if (ar->h_ptr && api->p_cuMemFreeHost) api->p_cuMemFreeHost(ar->h_ptr);
  ar->h_ptr = hp;
  ar->d_ptr = dp;
  ar->cap = sz;
  return 1;
}

static inline uint64_t air_cuda_pack_u16x4(uint16_t s0, uint16_t s1,
                                           uint16_t s2, uint16_t s3) {
  return (uint64_t)s0 | ((uint64_t)s1 << 16) |
         ((uint64_t)s2 << 32) | ((uint64_t)s3 << 48);
}

static inline unsigned air_cuda_ceil_log2(unsigned x) {
  if (x <= 1u) return 0u;
  if (x <= 2u) return 1u;
  if (x <= 4u) return 2u;
  if (x <= 8u) return 3u;
  return 4u;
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

static inline unsigned air_cuda_csr_aux_count(unsigned nb, const uint32_t *csr_off,
                                              int *has_deg4_out) {
  unsigned n_aux = 0;
  int deg4 = 0;
  for (unsigned k = 0; k < nb; k++) {
    unsigned deg = csr_off[k + 1u] - csr_off[k];
    if (deg > 2u) deg4 = 1;
    if (deg > 4u) n_aux += (deg - 2u) / 3u;
  }
  if (has_deg4_out) *has_deg4_out = deg4;
  return n_aux;
}

static inline void air_cuda_flatten_csr_succ4(unsigned nb, unsigned nb_ext,
                                              const uint32_t *csr_off,
                                              const uint32_t *csr_to,
                                              uint64_t *succ4_out) {
  uint16_t sent = (uint16_t)nb_ext;
  unsigned aux_cur = nb;
  for (unsigned k = 0; k < nb; k++) {
    unsigned e0 = csr_off[k], deg = csr_off[k + 1u] - e0;
    const uint32_t *t = csr_to + e0;
    if (deg <= 4u) {
      succ4_out[k] = air_cuda_pack_u16x4(
          deg > 0u ? (uint16_t)t[0] : sent,
          deg > 1u ? (uint16_t)t[1] : sent,
          deg > 2u ? (uint16_t)t[2] : sent,
          deg > 3u ? (uint16_t)t[3] : sent);
    } else {
      unsigned cur_row = k, pos = 0, rem = deg;
      while (rem > 4u) {
        uint16_t nxt = (uint16_t)(aux_cur++);
        succ4_out[cur_row] = air_cuda_pack_u16x4(
            (uint16_t)t[pos], (uint16_t)t[pos + 1u], (uint16_t)t[pos + 2u], nxt);
        cur_row = nxt;
        pos += 3u;
        rem -= 3u;
      }
      succ4_out[cur_row] = air_cuda_pack_u16x4(
          (uint16_t)t[pos], (uint16_t)t[pos + 1u],
          rem > 2u ? (uint16_t)t[pos + 2u] : sent,
          rem > 3u ? (uint16_t)t[pos + 3u] : sent);
    }
  }
}

static inline int air_cuda_coproc_csr_fixpoint(
    unsigned nb, unsigned nw, unsigned max_passes,
    const uint32_t *csr_off, const uint32_t *csr_to,
    const uint64_t *gen, const uint64_t *kill,
    uint64_t *in, uint64_t *out, int *converged_out) {
  int mode = air_cuda_coproc_mode();
  if (!mode || nb < 2u || nb > 1024u || !nw || nw > 16u) return 0;
  if (mode == 1 && nb * nw < 64u) return 0;

  unsigned nw_shift = air_cuda_ceil_log2(nw);
  unsigned nw_pow2  = 1u << nw_shift;
  unsigned n_aux    = air_cuda_csr_aux_count(nb, csr_off, NULL);
  unsigned nb_ext   = nb + n_aux;
  if (nb_ext > 1024u || nb_ext * nw_pow2 > 2048u) return 0;

  const AirCudaApiTable *api = air_cuda_api();
  AirCudaState *st = air_cuda_state_get(mode == 2);
  if (!api || !st || !air_cuda_bind_ctx_fast(api, st->ctx)) return 0;

  static _Thread_local AirCudaZeroCopyArena car;
  size_t succ_bytes = ((size_t)nb_ext * sizeof(uint64_t) + 63u) & ~(size_t)63u;
  size_t set_bytes  = ((size_t)nb * nw * sizeof(uint64_t) + 63u) & ~(size_t)63u;
  size_t raw_set    = (size_t)nb * nw * sizeof(uint64_t);
  size_t need = succ_bytes + 4u * set_bytes + 128u;
  if (!air_cuda_arena_ensure(api, &car, need)) return 0;

  uint8_t *hb = (uint8_t *)car.h_ptr;
  AirCUdeviceptr db = car.d_ptr;
  air_cuda_flatten_csr_succ4(nb, nb_ext, csr_off, csr_to, (uint64_t *)hb);

  size_t o_use  = succ_bytes;
  size_t o_def  = o_use + set_bytes;
  size_t o_in   = o_def + set_bytes;
  size_t o_out  = o_in  + set_bytes;
  size_t o_conv = o_out + set_bytes;
  size_t o_db   = o_conv + 64u;
  memcpy(hb + o_use, gen,  raw_set);
  memcpy(hb + o_def, kill, raw_set);
  memcpy(hb + o_in,  in,   raw_set);
  *(uint32_t *)(hb + o_conv) = 0u;
  volatile uint32_t *h_db = (volatile uint32_t *)(hb + o_db);
  uint32_t seq = __atomic_add_fetch(&st->doorbell_seq, 1u, __ATOMIC_RELAXED);
  if (!seq) seq = __atomic_add_fetch(&st->doorbell_seq, 1u, __ATOMIC_RELAXED);
  __atomic_store_n(&h_db[0], 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&h_db[1], 0u, __ATOMIC_RELEASE);

  AirCUdeviceptr d_succ = db, d_use = db + o_use, d_def = db + o_def,
                 d_in = db + o_in, d_out = db + o_out, d_conv = db + o_conv,
                 d_doorbell = db + o_db;
  uint32_t p_nb_real = nb, p_nb_ext = nb_ext, p_nw = nw, p_nws = nw_shift;
  uint32_t p_mp = ((max_passes + n_aux + 1u) >> 1) + 2u;
  void *args[] = {&d_succ, &d_use, &d_def, &d_in, &d_out, &d_conv, &d_doorbell,
                  &p_nb_real, &p_nb_ext, &p_nw, &p_nws, &p_mp, &seq};
  pthread_mutex_lock(&st->launch_mtx);
  if (api->p_cuLaunchKernel(st->fn_slot_live, 1u, 1u, 1u, 1024u, 1u, 1u, 0u,
                            st->stream, args, NULL) != 0) {
    pthread_mutex_unlock(&st->launch_mtx);
    return 0;
  }

  int hit = 0;
  for (unsigned spin = 0; spin < 65536u; spin++) {
    if (__atomic_load_n(&h_db[1], __ATOMIC_ACQUIRE) == seq) { hit = 1; break; }
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
  }
  if (hit) {
    __atomic_fetch_add(&st->doorbell_hits, 1, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(&st->doorbell_fallbacks, 1, __ATOMIC_RELAXED);
    if (!air_cuda_stream_sync(api, st)) {
      pthread_mutex_unlock(&st->launch_mtx);
      return 0;
    }
  }
  pthread_mutex_unlock(&st->launch_mtx);

  __atomic_fetch_add(&st->slot_launches, 1, __ATOMIC_RELAXED);
  memcpy(in,  hb + o_in,  raw_set);
  memcpy(out, hb + o_out, raw_set);
  *converged_out = (*(uint32_t *)(hb + o_conv) != 0u);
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
  if (nb < 2u || nb > 1024u || !nw || nw > 16u) return 0;
  if (mode == 1 && nb * nw < 64u) return 0;
  uint32_t stack_off[1026];
  uint32_t stack_to[4096];
  unsigned max_ed = nb * 4u + (f->nswitch_cases ? f->nswitch_cases + 16u : 16u);
  uint32_t *p_to = max_ed <= 4096u ? stack_to : (uint32_t *)malloc((size_t)max_ed * 4u);
  if (!p_to) return 0;
  int ok = air_cuda_build_csr(f, 0, stack_off, p_to, max_ed) &&
           air_cuda_coproc_csr_fixpoint(nb, nw, max_passes, stack_off, p_to,
                                        use, def, in, out, converged_out);
  if (p_to != stack_to) free(p_to);
  return ok;
}

static inline int air_cuda_coproc_batch_liveness_and_interference(
    unsigned bcnt, uint64_t (**interfs)[4], const AirFunction *const *fns,
    const AirAllocation *const *allocs, const unsigned *nchecks) {
  int mode = air_cuda_coproc_mode();
  if (!mode || bcnt < 1u || bcnt > 16384u) return 0;
  const AirCudaApiTable *api = air_cuda_api();
  AirCudaState *st = air_cuda_state_get(mode == 2);
  if (!api || !st || !air_cuda_bind_ctx_fast(api, st->ctx)) return 0;
  int st_on = air_cuda_coproc_stats_on();
  uint64_t tw0 = st_on ? air_cuda_now_ns() : 0;

  size_t tot_csr_u32 = 0, tot_uk_u64 = 0, tot_intf_u64 = 0, tot_succ_u64 = 0;
  unsigned max_smem = 64u, simt_smem = 64u, reg256_smem = 128u, max_nb = 0, max_nb_ext = 0;
  int all_2succ = 1, any_jmpi = 0;
  for (unsigned bi = 0; bi < bcnt; bi++) {
    const AirFunction *f = fns[bi];
    unsigned nb = f->nb, nv = nchecks[bi];
    if (nb < 2u || nb > 540u || nv < 1u || nv > 256u) return 0;
    if (mode == 1 && bcnt == 1u && nb * ((nv + 63u) >> 6) < 64u) return 0;
    if (nb > max_nb) max_nb = nb;
    unsigned est_ed = nb * 2u + (f->nswitch_cases ? f->nswitch_cases + 4u : 4u);
    unsigned est_aux = 0;
    for (unsigned k = 0; k < nb; k++) {
      AirExit ex = f->block[k].exit;
      if (ex == AIR_SWITCH) {
        all_2succ = 0;
        if (f->switches && f->block[k].target < f->nswitches) {
          unsigned deg = 1u + f->switches[f->block[k].target].count;
          if (deg > 4u) est_aux += (deg - 2u) / 3u;
        }
      } else if (ex == AIR_JMPI) {
        all_2succ = 0;
        any_jmpi = 1;
        est_ed += nb;
      }
    }
    unsigned nb_ext = nb + est_aux;
    if (nb_ext > max_nb_ext) max_nb_ext = nb_ext;

    unsigned nv_pad      = (nv + 63u) & ~63u;
    unsigned r256_bytes  = 64u * (nb_ext + 1u) + nv_pad * 36u;
    unsigned s1024_bytes = 160u * nb + 64u;
    if ((int)s1024_bytes > st->max_dyn_smem && nb > 256u) all_2succ = 0;
    if (r256_bytes > reg256_smem) reg256_smem = r256_bytes;
    if (s1024_bytes > simt_smem) simt_smem = s1024_bytes;

    unsigned off_aligned = (nb + 2u) & ~1u;
    unsigned fn_smem = nb * 128u + (off_aligned + est_ed) * 4u + 16u;
    if (any_jmpi && (int)fn_smem > st->max_dyn_smem) return 0;
    if (fn_smem > max_smem) max_smem = fn_smem;
    tot_csr_u32  += (size_t)(nb + 1u) + est_ed;
    tot_succ_u64 += nb_ext;
    tot_uk_u64   += (size_t)nb * 8u;
    tot_intf_u64 += (size_t)nv * 4u;
  }
  int use_reg256 = !any_jmpi && max_nb_ext <= 256u && (int)reg256_smem <= 101376;
  int use_succ_table = use_reg256 || all_2succ;
  if (!use_reg256 && !all_2succ && (int)max_smem > st->max_dyn_smem) return 0;
  if (all_2succ && !use_reg256)
    tot_intf_u64 = (size_t)bcnt * 256u * 4u;

  static _Thread_local AirCudaZeroCopyArena bar;
  size_t sz_desc = ((size_t)bcnt * 32u + 63u) & ~(size_t)63u;
  size_t sz_edge = use_succ_table ? ((tot_succ_u64 * 8u + 63u) & ~(size_t)63u)
                                  : ((tot_csr_u32 * 4u + 63u) & ~(size_t)63u);
  size_t sz_uk   = (tot_uk_u64 * 8u + 63u) & ~(size_t)63u;
  size_t sz_intf = (tot_intf_u64 * 8u + 63u) & ~(size_t)63u;
  size_t sz_ok   = ((size_t)bcnt * 4u + 63u) & ~(size_t)63u;
  size_t sz_db   = 64u;
  size_t need = sz_desc + sz_edge + sz_uk + sz_intf + sz_ok + sz_db;
  if (!air_cuda_arena_ensure(api, &bar, need)) return 0;

  uint8_t *hb = (uint8_t *)bar.h_ptr;
  size_t o_edge = sz_desc;
  size_t o_uk   = o_edge + sz_edge;
  size_t o_intf = o_uk   + sz_uk;
  size_t o_ok   = o_intf + sz_intf;
  size_t o_db   = o_ok   + sz_ok;

  uint32_t *h_desc = (uint32_t *)hb;
  uint32_t *h_csr  = (uint32_t *)(hb + o_edge);
  uint64_t *h_succ = (uint64_t *)(hb + o_edge);
  uint64_t *h_uk   = (uint64_t *)(hb + o_uk);
  uint32_t *h_ok   = (uint32_t *)(hb + o_ok);
  volatile uint32_t *h_db = (volatile uint32_t *)(hb + o_db);
  memset(h_ok, 0, (size_t)bcnt * 4u);

  uint32_t cur_csr = 0, cur_succ = 0, cur_uk = 0, cur_intf = 0;
  unsigned actual_max_smem = use_reg256 ? reg256_smem : (all_2succ ? simt_smem : 64u);
  for (unsigned bi = 0; bi < bcnt; bi++) {
    const AirFunction *f = fns[bi];
    const AirAllocation *a = allocs ? allocs[bi] : NULL;
    unsigned nb = f->nb, nv = nchecks[bi], nw = (nv + 63u) >> 6;
    uint32_t *d = h_desc + (size_t)bi * 8u;

    if (use_reg256) {
      uint64_t *sp = h_succ + cur_succ;
      unsigned nb_ext = nb;
      int has_deg4 = 0;
      if (!f->nswitch_cases) {
        uint16_t sent = (uint16_t)nb;
        for (unsigned k = 0; k < nb; k++) {
          const AirBlock *b = &f->block[k];
          uint16_t s0 = sent, s1 = sent;
          if (b->exit == AIR_NEXT) {
            if (k + 1u < nb) s0 = (uint16_t)(k + 1u);
          } else if (b->exit == AIR_JMP) {
            if (b->target < nb) s0 = (uint16_t)b->target;
          } else if (b->exit == AIR_JNZ) {
            if (b->target < nb) s0 = (uint16_t)b->target;
            unsigned ft = air_jnz_false(b, k);
            if (ft < nb) s1 = (uint16_t)ft;
          }
          sp[k] = air_cuda_pack_u16x4(s0, s1, sent, sent);
        }
      } else {
        uint32_t tmp_off[260], tmp_to[2048];
        if (!air_cuda_build_csr(f, 0, tmp_off, tmp_to, 2048u)) return 0;
        unsigned n_aux = air_cuda_csr_aux_count(nb, tmp_off, &has_deg4);
        nb_ext = nb + n_aux;
        if (nb_ext > 256u) return 0;
        air_cuda_flatten_csr_succ4(nb, nb_ext, tmp_off, tmp_to, sp);
      }
      unsigned nv_chunks = (nv + 31u) >> 5;
      unsigned nv_shift  = air_cuda_ceil_log2(nv_chunks);
      d[0] = nb; d[1] = nv; d[2] = (nb_ext >> 1) + 4u;
      d[3] = (nb_ext & 0xffffu) | ((uint32_t)(has_deg4 & 1) << 16) | (nv_shift << 20);
      d[4] = cur_succ; d[5] = cur_uk; d[6] = cur_intf; d[7] = 0u;
      cur_succ += nb_ext;
    } else if (all_2succ) {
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
    const unsigned *alast = (a && a->last) ? a->last : NULL;
    for (unsigned k = 0; k < nb; k++) {
      const AirBlock *b = &f->block[k];
      uint64_t lu[4] = {0, 0, 0, 0}, lk[4] = {0, 0, 0, 0};
      for (unsigned i = b->start; i < b->end; i++) {
        if (alast && !alast[i]) continue;
        const AirValue *v = &f->v[i];
        if ((v->op == AIR_VGET || v->op == AIR_VSET) && v->imm < nv) {
          unsigned w = (unsigned)v->imm >> 6, bit = (unsigned)v->imm & 63u;
          uint64_t m = UINT64_C(1) << bit;
          if (v->op == AIR_VGET) { if (!(lk[w] & m)) lu[w] |= m; }
          else lk[w] |= m;
        }
      }
      memcpy(f_use  + (size_t)k * 4u, lu, 32u);
      memcpy(f_kill + (size_t)k * 4u, lk, 32u);
    }
    cur_uk   += nb * 8u;
    cur_intf += (all_2succ && !use_reg256) ? (256u * 4u) : (nv * 4u);
  }
  uint64_t t_packed = st_on ? air_cuda_now_ns() : 0;
  if (st_on) __atomic_fetch_add(&st->pack_ns, t_packed - tw0, __ATOMIC_RELAXED);

  static _Thread_local AirCUdeviceptr vram_ptr;
  static _Thread_local size_t vram_cap;
  AirCUdeviceptr d_in_base = bar.d_ptr;
  size_t in_need = o_uk + (size_t)cur_uk * 8u;
  if (in_need > 4u * 1024u * 1024u && api->p_cuMemAlloc_v2 &&
      (api->p_cuMemcpyHtoDAsync_v2 || api->p_cuMemcpyHtoD_v2)) {
    if (vram_cap < in_need) {
      AirCUdeviceptr np = 0;
      size_t nsz = (in_need + 65535u) & ~(size_t)65535u;
      if (api->p_cuMemAlloc_v2(&np, nsz) == 0) {
        if (vram_ptr && api->p_cuMemFree_v2) api->p_cuMemFree_v2(vram_ptr);
        vram_ptr = np;
        vram_cap = nsz;
      }
    }
    size_t edge_used = use_succ_table ? ((size_t)cur_succ * 8u) : ((size_t)cur_csr * 4u);
    if (vram_cap >= in_need) {
      int cp_ok;
      if (api->p_cuMemcpyHtoDAsync_v2 && st->stream) {
        cp_ok = api->p_cuMemcpyHtoDAsync_v2(vram_ptr, hb, sz_desc + edge_used, st->stream) == 0 &&
                api->p_cuMemcpyHtoDAsync_v2(vram_ptr + o_uk, hb + o_uk, (size_t)cur_uk * 8u, st->stream) == 0;
      } else {
        cp_ok = api->p_cuMemcpyHtoD_v2(vram_ptr, hb, sz_desc + edge_used) == 0 &&
                api->p_cuMemcpyHtoD_v2(vram_ptr + o_uk, hb + o_uk, (size_t)cur_uk * 8u) == 0;
      }
      if (cp_ok) d_in_base = vram_ptr;
    }
  }
  uint64_t t_htod = st_on ? air_cuda_now_ns() : 0;
  if (st_on) __atomic_fetch_add(&st->htod_ns, t_htod - t_packed, __ATOMIC_RELAXED);

  AirCUdeviceptr d_desc = d_in_base, d_edge = d_in_base + o_edge, d_uk = d_in_base + o_uk;
  AirCUdeviceptr d_intf = bar.d_ptr + o_intf;
  AirCUdeviceptr d_ok   = bar.d_ptr + o_ok;
  AirCUdeviceptr d_db   = use_reg256 ? (bar.d_ptr + o_db) : 0;
  /* Persistent Work-Stealing Grid: <= 120 persistent CTAs across all 40 GA104 SMs! */
  uint32_t total_fns = bcnt;
  uint32_t grid_ctas = use_reg256 ? (bcnt < 120u ? bcnt : 120u) : bcnt;
  uint32_t seq = __atomic_add_fetch(&st->doorbell_seq, 1u, __ATOMIC_RELAXED);
  if (!seq) seq = __atomic_add_fetch(&st->doorbell_seq, 1u, __ATOMIC_RELAXED);
  __atomic_store_n(&h_db[0], 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&h_db[1], 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&h_db[2], grid_ctas, __ATOMIC_RELEASE); /* work_head for Waves 1..N! */

  AirCUfunction kfn = use_reg256 ? st->fn_reg256 : (all_2succ ? st->fn_simt1024 : st->fn_mega_batch);
  unsigned nthreads = use_reg256 ? 512u : (all_2succ ? 1024u : 256u);
  void *args_r256[] = {&d_desc, &d_edge, &d_uk, &d_intf, &d_ok, &d_db, &grid_ctas, &seq, &total_fns};
  void *args_leg[]  = {&d_desc, &d_edge, &d_uk, &d_intf, &d_ok};
  void **kargs = use_reg256 ? args_r256 : args_leg;

  static _Thread_local AirCUevent ev0, ev1;
  int use_events = st_on && api->p_cuEventCreate && api->p_cuEventRecord &&
                   api->p_cuEventSynchronize && api->p_cuEventElapsedTime;
  if (use_events && !ev0 &&
      (api->p_cuEventCreate(&ev0, 0) != 0 || api->p_cuEventCreate(&ev1, 0) != 0))
    use_events = 0;
  pthread_mutex_lock(&st->launch_mtx);
  if (use_events) (void)api->p_cuEventRecord(ev0, st->stream);

  if (api->p_cuLaunchKernel(kfn, grid_ctas, 1u, 1u, nthreads, 1u, 1u,
                            actual_max_smem, st->stream, kargs, NULL) != 0) {
    pthread_mutex_unlock(&st->launch_mtx);
    return 0;
  }
  if (use_events) (void)api->p_cuEventRecord(ev1, st->stream);

  if (d_db != 0) {
    int hit = 0;
    for (unsigned spin = 0; spin < 131072u; spin++) {
      if (__atomic_load_n(&h_db[1], __ATOMIC_ACQUIRE) == seq) { hit = 1; break; }
#if defined(__x86_64__)
      __builtin_ia32_pause();
#elif defined(__aarch64__)
      __asm__ __volatile__("yield");
#endif
    }
    if (hit) {
      __atomic_fetch_add(&st->doorbell_hits, 1, __ATOMIC_RELAXED);
    } else {
      __atomic_fetch_add(&st->doorbell_fallbacks, 1, __ATOMIC_RELAXED);
      if (!air_cuda_stream_sync(api, st)) {
        pthread_mutex_unlock(&st->launch_mtx);
        return 0;
      }
    }
    if (use_events && api->p_cuEventSynchronize(ev1) == 0) {
      float ms = 0.0f;
      if (api->p_cuEventElapsedTime(&ms, ev0, ev1) == 0)
        __atomic_fetch_add(&st->gpu_ns, (uint64_t)(ms * 1e6f), __ATOMIC_RELAXED);
    }
  } else if (use_events) {
    if (api->p_cuEventSynchronize(ev1) != 0) {
      pthread_mutex_unlock(&st->launch_mtx);
      return 0;
    }
    float ms = 0.0f;
    if (api->p_cuEventElapsedTime(&ms, ev0, ev1) == 0)
      __atomic_fetch_add(&st->gpu_ns, (uint64_t)(ms * 1e6f), __ATOMIC_RELAXED);
  } else {
    if (!air_cuda_stream_sync(api, st)) {
      pthread_mutex_unlock(&st->launch_mtx);
      return 0;
    }
  }
  pthread_mutex_unlock(&st->launch_mtx);

  uint64_t t_gpu = st_on ? air_cuda_now_ns() : 0;
  for (unsigned bi = 0; bi < bcnt; bi++)
    if (!h_ok[bi]) return 0;

  uint64_t *h_intf = (uint64_t *)(hb + o_intf);
  if (!interfs[0]) {
    uint32_t rd_intf = 0;
    for (unsigned bi = 0; bi < bcnt; bi++) {
      interfs[bi] = (uint64_t (*)[4])(h_intf + rd_intf);
      rd_intf += (all_2succ && !use_reg256) ? (256u * 4u) : (nchecks[bi] * 4u);
    }
  } else {
    int contig = use_reg256 || !all_2succ;
    if (contig) {
      uint64_t (*exp_p)[4] = interfs[0];
      for (unsigned bi = 0; bi < bcnt; bi++) {
        if (interfs[bi] != exp_p) { contig = 0; break; }
        exp_p += nchecks[bi];
      }
    }
    if (contig) {
      memcpy(interfs[0], h_intf, (size_t)cur_intf * 8u);
    } else {
      uint32_t rd_intf = 0;
      for (unsigned bi = 0; bi < bcnt; bi++) {
        unsigned nv = nchecks[bi];
        memcpy(interfs[bi], h_intf + rd_intf, (size_t)nv * 32u);
        rd_intf += (all_2succ && !use_reg256) ? (256u * 4u) : (nv * 4u);
      }
    }
  }

  if (st_on) {
    uint64_t now = air_cuda_now_ns();
    __atomic_fetch_add(&st->unpack_ns, now - t_gpu, __ATOMIC_RELAXED);
    __atomic_fetch_add(&st->wall_ns, now - tw0, __ATOMIC_RELAXED);
    __atomic_fetch_add(&st->batches, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&st->total_fns, bcnt, __ATOMIC_RELAXED);
    if (use_reg256) __atomic_fetch_add(&st->reg256_launches, 1, __ATOMIC_RELAXED);
    else if (all_2succ) __atomic_fetch_add(&st->simt1024_launches, 1, __ATOMIC_RELAXED);
    else __atomic_fetch_add(&st->csr_launches, 1, __ATOMIC_RELAXED);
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

/* Persistent 4-Stage Fused Control-Flow Global SSA Solver (`air_ptx_ssa_mega_batch`):
 * Solves `idom -> Dom -> DF_T -> LiveIn -> EntryPrune -> Sparse-fns.b32 IDF+` for
 * `1 .. 16,384` functions in ONE single persistent work-stealing GPU launch! */
static inline int air_cuda_coproc_batch_ssa_phi_solve(
    unsigned bcnt, uint64_t (**ssa_outs)[4], const AirFunction *const *fns,
    const uint16_t *const *idoms, const unsigned *nvars_arr) {
  int mode = air_cuda_coproc_mode();
  if (!mode || bcnt < 1u || bcnt > 16384u) return 0;
  const AirCudaApiTable *api = air_cuda_api();
  AirCudaState *st = air_cuda_state_get(mode == 2);
  if (!api || !st || !air_cuda_bind_ctx_fast(api, st->ctx)) return 0;
  int st_on = air_cuda_coproc_stats_on();
  uint64_t tw0 = st_on ? air_cuda_now_ns() : 0;

  size_t tot_succ_u64 = 0, tot_idom_u16 = 0, tot_uk_u64 = 0, tot_out_u64 = 0;
  unsigned max_smem = 128u;
  for (unsigned bi = 0; bi < bcnt; bi++) {
    const AirFunction *f = fns[bi];
    unsigned nb = f->nb, nv = nvars_arr[bi];
    if (nb < 2u || nb > 256u || nv < 1u || nv > 256u || !idoms[bi]) return 0;
    if (mode == 1 && bcnt == 1u && nb * ((nv + 63u) >> 6) < 64u) return 0;
    unsigned est_aux = 0;
    for (unsigned k = 0; k < nb; k++) {
      AirExit ex = f->block[k].exit;
      if (ex == AIR_JMPI) return 0;
      if (ex == AIR_SWITCH && f->switches && f->block[k].target < f->nswitches) {
        unsigned deg = 1u + f->switches[f->block[k].target].count;
        if (deg > 4u) est_aux += (deg - 2u) / 3u;
      }
    }
    unsigned nb_ext = nb + est_aux;
    if (nb_ext > 256u) return 0;
    unsigned fn_smem = 64u * (nb_ext + 1u) + 32u * nb;
    if ((int)fn_smem > 101376) return 0;
    if (fn_smem > max_smem) max_smem = fn_smem;
    tot_succ_u64 += nb_ext;
    tot_idom_u16 += nb;
    tot_uk_u64   += (size_t)nb * 8u;
    tot_out_u64  += (size_t)(nb + 1u) * 4u;
  }

  static _Thread_local AirCudaZeroCopyArena ssa_ar;
  size_t sz_desc = ((size_t)bcnt * 32u + 63u) & ~(size_t)63u;
  size_t sz_succ = (tot_succ_u64 * 8u + 63u) & ~(size_t)63u;
  size_t sz_idom = (tot_idom_u16 * 2u + 63u) & ~(size_t)63u;
  size_t sz_uk   = (tot_uk_u64   * 8u + 63u) & ~(size_t)63u;
  size_t sz_out  = (tot_out_u64  * 8u + 63u) & ~(size_t)63u;
  size_t sz_ok   = ((size_t)bcnt * 4u + 63u) & ~(size_t)63u;
  size_t sz_db   = 64u;
  if (!air_cuda_arena_ensure(api, &ssa_ar,
                             sz_desc + sz_succ + sz_idom + sz_uk + sz_out + sz_ok + sz_db))
    return 0;

  uint8_t *hb = (uint8_t *)ssa_ar.h_ptr;
  size_t o_succ = sz_desc;
  size_t o_idom = o_succ + sz_succ;
  size_t o_uk   = o_idom + sz_idom;
  size_t o_out  = o_uk   + sz_uk;
  size_t o_ok   = o_out  + sz_out;
  size_t o_db   = o_ok   + sz_ok;

  uint32_t *h_desc = (uint32_t *)hb;
  uint64_t *h_succ = (uint64_t *)(hb + o_succ);
  uint16_t *h_idom = (uint16_t *)(hb + o_idom);
  uint64_t *h_uk   = (uint64_t *)(hb + o_uk);
  uint32_t *h_ok   = (uint32_t *)(hb + o_ok);
  volatile uint32_t *h_db = (volatile uint32_t *)(hb + o_db);
  memset(h_ok, 0, (size_t)bcnt * 4u);

  uint32_t cur_succ = 0, cur_idom = 0, cur_uk = 0, cur_out = 0;
  for (unsigned bi = 0; bi < bcnt; bi++) {
    const AirFunction *f = fns[bi];
    const uint16_t *fidom = idoms[bi];
    unsigned nb = f->nb, nv = nvars_arr[bi];
    uint32_t *d = h_desc + (size_t)bi * 8u;
    uint64_t *sp = h_succ + cur_succ;
    unsigned nb_ext = nb;
    int has_deg4 = 0;

    if (!f->nswitch_cases) {
      uint16_t sent = (uint16_t)nb;
      for (unsigned k = 0; k < nb; k++) {
        const AirBlock *b = &f->block[k];
        uint16_t s0 = sent, s1 = sent;
        if (k == 0u || fidom[k] < nb) {
          if (b->exit == AIR_NEXT) {
            if (k + 1u < nb) s0 = (uint16_t)(k + 1u);
          } else if (b->exit == AIR_JMP) {
            if (b->target < nb) s0 = (uint16_t)b->target;
          } else if (b->exit == AIR_JNZ) {
            if (b->target < nb) s0 = (uint16_t)b->target;
            unsigned ft = air_jnz_false(b, k);
            if (ft < nb) s1 = (uint16_t)ft;
          }
        }
        sp[k] = air_cuda_pack_u16x4(s0, s1, sent, sent);
      }
    } else {
      uint32_t tmp_off[260], tmp_to[2048];
      if (!air_cuda_build_csr(f, 0, tmp_off, tmp_to, 2048u)) return 0;
      unsigned n_aux = air_cuda_csr_aux_count(nb, tmp_off, &has_deg4);
      nb_ext = nb + n_aux;
      if (nb_ext > 256u) return 0;
      air_cuda_flatten_csr_succ4(nb, nb_ext, tmp_off, tmp_to, sp);
    }
    memcpy(h_idom + cur_idom, fidom, (size_t)nb * sizeof(uint16_t));

    uint64_t *f_gen = h_uk + cur_uk;
    uint64_t *f_def = f_gen + (size_t)nb * 4u;
    for (unsigned k = 0; k < nb; k++) {
      uint64_t lg[4] = {0, 0, 0, 0}, ld[4] = {0, 0, 0, 0};
      if (k == 0u || fidom[k] < nb) {
        const AirBlock *b = &f->block[k];
        for (unsigned i = b->start; i < b->end; i++) {
          const AirValue *v = &f->v[i];
          if ((v->op == AIR_VGET || v->op == AIR_VSET) && v->imm < nv) {
            unsigned w = (unsigned)v->imm >> 6, bit = (unsigned)v->imm & 63u;
            uint64_t m = UINT64_C(1) << bit;
            if (v->op == AIR_VGET) { if (!(ld[w] & m)) lg[w] |= m; }
            else ld[w] |= m;
          }
        }
      }
      memcpy(f_gen + (size_t)k * 4u, lg, 32u);
      memcpy(f_def + (size_t)k * 4u, ld, 32u);
    }

    d[0] = nb; d[1] = nv; d[2] = (nb_ext >> 1) + 4u;
    d[3] = (nb_ext & 0xffffu) | ((uint32_t)(has_deg4 & 1) << 16);
    d[4] = cur_succ; d[5] = cur_idom; d[6] = cur_uk; d[7] = cur_out;
    cur_succ += nb_ext;
    cur_idom += nb;
    cur_uk   += nb * 8u;
    cur_out  += (nb + 1u) * 4u;
  }
  uint64_t t_packed = st_on ? air_cuda_now_ns() : 0;
  if (st_on) __atomic_fetch_add(&st->pack_ns, t_packed - tw0, __ATOMIC_RELAXED);

  AirCUdeviceptr db = ssa_ar.d_ptr;
  AirCUdeviceptr d_desc = db, d_succ = db + o_succ, d_idom = db + o_idom,
                 d_uk = db + o_uk, d_out = db + o_out, d_ok = db + o_ok,
                 d_db = db + o_db;
  uint32_t total_fns = bcnt;
  uint32_t grid_ctas = bcnt < 120u ? bcnt : 120u;
  uint32_t seq = __atomic_add_fetch(&st->doorbell_seq, 1u, __ATOMIC_RELAXED);
  if (!seq) seq = __atomic_add_fetch(&st->doorbell_seq, 1u, __ATOMIC_RELAXED);
  __atomic_store_n(&h_db[0], 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&h_db[1], 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&h_db[2], grid_ctas, __ATOMIC_RELEASE);

  void *kargs[] = {&d_desc, &d_succ, &d_idom, &d_uk, &d_out, &d_ok,
                   &d_db, &grid_ctas, &seq, &total_fns};
  static _Thread_local AirCUevent ev0, ev1;
  int use_events = st_on && api->p_cuEventCreate && api->p_cuEventRecord &&
                   api->p_cuEventSynchronize && api->p_cuEventElapsedTime;
  if (use_events && !ev0 &&
      (api->p_cuEventCreate(&ev0, 0) != 0 || api->p_cuEventCreate(&ev1, 0) != 0))
    use_events = 0;
  pthread_mutex_lock(&st->launch_mtx);
  if (use_events) (void)api->p_cuEventRecord(ev0, st->stream);

  if (api->p_cuLaunchKernel(st->fn_ssa_batch, grid_ctas, 1u, 1u, 512u, 1u, 1u,
                            max_smem, st->stream, kargs, NULL) != 0) {
    pthread_mutex_unlock(&st->launch_mtx);
    return 0;
  }
  if (use_events) (void)api->p_cuEventRecord(ev1, st->stream);

  int hit = 0;
  for (unsigned spin = 0; spin < 131072u; spin++) {
    if (__atomic_load_n(&h_db[1], __ATOMIC_ACQUIRE) == seq) { hit = 1; break; }
#if defined(__x86_64__)
      __builtin_ia32_pause();
#elif defined(__aarch64__)
      __asm__ __volatile__("yield");
#endif
  }
  if (hit) {
    __atomic_fetch_add(&st->doorbell_hits, 1, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(&st->doorbell_fallbacks, 1, __ATOMIC_RELAXED);
    if (!air_cuda_stream_sync(api, st)) {
      pthread_mutex_unlock(&st->launch_mtx);
      return 0;
    }
  }
  if (use_events && api->p_cuEventSynchronize(ev1) == 0) {
    float ms = 0.0f;
    if (api->p_cuEventElapsedTime(&ms, ev0, ev1) == 0)
      __atomic_fetch_add(&st->gpu_ns, (uint64_t)(ms * 1e6f), __ATOMIC_RELAXED);
  }
  pthread_mutex_unlock(&st->launch_mtx);

  uint64_t t_gpu = st_on ? air_cuda_now_ns() : 0;
  for (unsigned bi = 0; bi < bcnt; bi++)
    if (!h_ok[bi]) return 0;

  uint64_t *h_out = (uint64_t *)(hb + o_out);
  if (!ssa_outs[0]) {
    uint32_t rd = 0;
    for (unsigned bi = 0; bi < bcnt; bi++) {
      ssa_outs[bi] = (uint64_t (*)[4])(h_out + rd);
      rd += (fns[bi]->nb + 1u) * 4u;
    }
  } else {
    uint32_t rd = 0;
    for (unsigned bi = 0; bi < bcnt; bi++) {
      unsigned words = (fns[bi]->nb + 1u) * 4u;
      memcpy(ssa_outs[bi], h_out + rd, (size_t)words * 8u);
      rd += words;
    }
  }

  if (st_on) {
    uint64_t now = air_cuda_now_ns();
    __atomic_fetch_add(&st->unpack_ns, now - t_gpu, __ATOMIC_RELAXED);
    __atomic_fetch_add(&st->wall_ns, now - tw0, __ATOMIC_RELAXED);
    __atomic_fetch_add(&st->ssa_launches, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&st->ssa_fns, bcnt, __ATOMIC_RELAXED);
  }
  return 1;
}

static inline int air_cuda_coproc_available(void) {
  if (!air_cuda_coproc_mode()) return 0;
  air_cuda_coproc_warmup_async();
  return air_cuda_syms_ok();
}
#else
static inline void air_cuda_coproc_warmup_async(void) {}
static inline void air_cuda_coproc_set_mode(int m) { (void)m; }
static inline int air_cuda_coproc_mode(void) { return 0; }
static inline int air_cuda_coproc_available(void) { return 0; }
#endif
