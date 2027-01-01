#include "air/bc_vm.h"
#include "scalar_profile.h"
#include "air/atomic_rmw.h"
#include "air/block_ir.h"
#include "air/switch.h"
#include "air/text.h"
#include "air/x64_bmi.h"
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Threading: pthreads on POSIX hosts, C11 threads where pthreads is absent,
 * and no threads on wasm (spawn reports AIR_INTERPRET_UNSUPPORTED). */
#if !defined(__wasm__) && !defined(__EMSCRIPTEN__) && \
    (defined(__unix__) || defined(__APPLE__))
#  define AIR_VM_USE_PTHREAD 1
#  define AIR_VM_HAVE_THREADS 1
#  include <pthread.h>
#  include <sched.h>
#elif !defined(__wasm__) && !defined(__EMSCRIPTEN__) && \
      !defined(__STDC_NO_THREADS__) && defined(__has_include)
#  if __has_include(<threads.h>)
#    define AIR_VM_HAVE_THREADS 1
#    include <threads.h>
#  endif
#endif
#ifndef AIR_VM_HAVE_THREADS
#  define AIR_VM_HAVE_THREADS 0
#endif
#ifndef AIR_VM_USE_PTHREAD
#  define AIR_VM_USE_PTHREAD 0
#endif

#if AIR_VM_HAVE_THREADS
#  if AIR_VM_USE_PTHREAD
typedef pthread_mutex_t AirVmMutex;
typedef pthread_cond_t AirVmCond;
typedef pthread_t AirVmThread;
static int vm_mutex_init(AirVmMutex *m) { return pthread_mutex_init(m, NULL); }
static void vm_mutex_destroy(AirVmMutex *m) { pthread_mutex_destroy(m); }
static void vm_mutex_lock(AirVmMutex *m) { pthread_mutex_lock(m); }
static void vm_mutex_unlock(AirVmMutex *m) { pthread_mutex_unlock(m); }
static int vm_mutex_trylock(AirVmMutex *m) { return pthread_mutex_trylock(m) == 0; }
static int vm_cond_init(AirVmCond *c) { return pthread_cond_init(c, NULL); }
static void vm_cond_destroy(AirVmCond *c) { pthread_cond_destroy(c); }
static void vm_cond_wait(AirVmCond *c, AirVmMutex *m) { pthread_cond_wait(c, m); }
static void vm_cond_signal(AirVmCond *c) { pthread_cond_signal(c); }
static void vm_cond_broadcast(AirVmCond *c) { pthread_cond_broadcast(c); }
static void vm_thread_yield(void) { sched_yield(); }
#  else
typedef mtx_t AirVmMutex;
typedef cnd_t AirVmCond;
typedef thrd_t AirVmThread;
static int vm_mutex_init(AirVmMutex *m) { return mtx_init(m, mtx_plain) == thrd_success ? 0 : 1; }
static void vm_mutex_destroy(AirVmMutex *m) { mtx_destroy(m); }
static void vm_mutex_lock(AirVmMutex *m) { mtx_lock(m); }
static void vm_mutex_unlock(AirVmMutex *m) { mtx_unlock(m); }
static int vm_mutex_trylock(AirVmMutex *m) { return mtx_trylock(m) == thrd_success; }
static int vm_cond_init(AirVmCond *c) { return cnd_init(c) == thrd_success ? 0 : 1; }
static void vm_cond_destroy(AirVmCond *c) { cnd_destroy(c); }
static void vm_cond_wait(AirVmCond *c, AirVmMutex *m) { cnd_wait(c, m); }
static void vm_cond_signal(AirVmCond *c) { cnd_signal(c); }
static void vm_cond_broadcast(AirVmCond *c) { cnd_broadcast(c); }
static void vm_thread_yield(void) { thrd_yield(); }
#  endif
#else
/* No host thread to yield in the single-threaded VM. */
static void vm_thread_yield(void) {}
#endif

/* A small mutex wrapper: a real mutex with threads, a no-op otherwise. */
#if AIR_VM_HAVE_THREADS
typedef struct { AirVmMutex m; } AirVmLock;
static void vm_lock_init(AirVmLock *l) { vm_mutex_init(&l->m); }
static void vm_lock_destroy(AirVmLock *l) { vm_mutex_destroy(&l->m); }
static void vm_lock(AirVmLock *l) { vm_mutex_lock(&l->m); }
static void vm_unlock(AirVmLock *l) { vm_mutex_unlock(&l->m); }
#else
typedef struct { int unused; } AirVmLock;
static void vm_lock_init(AirVmLock *l) { (void)l; }
static void vm_lock_destroy(AirVmLock *l) { (void)l; }
static void vm_lock(AirVmLock *l) { (void)l; }
static void vm_unlock(AirVmLock *l) { (void)l; }
#endif

/* Blocking-primitive objects keyed by guest address. Entries are individually
 * allocated so growing the table never invalidates a pointer a waiting thread
 * holds. */
#if AIR_VM_HAVE_THREADS
typedef struct AirVmSync {
  uint64_t addr;
  AirVmMutex mutex;
  AirVmCond cond;
  unsigned users;             /* Thread handles that may still reach it */
} AirVmSync;
#else
typedef struct AirVmSync { uint64_t addr; } AirVmSync;
#endif

enum { AIR_VM_ATOMIC_STRIPES = 64 };

/* Guest heap block header stored directly in guest linear memory immediately
 * before the returned payload offset. Keeping metadata inline allows
 * O(1)-adjacent coalescing without allocating host side nodes per alloc. */
typedef struct {
  uint32_t magic;
  uint32_t in_use;
  uint64_t size; /* Payload bytes, always 8-byte aligned */
} GuestAllocHdr;

/* SysV fixed-argument register classification; defined with the frame code
 * and reused by air_vm_add_function to cache per-function frame geometry. */
static void vm_classify_fixed_arg(const AirFunction *f, unsigned i,
                                  unsigned *gi, unsigned *xi, unsigned *st);

/* Per-activation frame for interpreted calls. Buffers are owned by the depth
 * slot and reused across calls: recursion at a given depth recycles the same
 * allocations instead of calloc/free churn on every call. */
typedef struct {
  unsigned fn_idx;
  unsigned block_idx;
  unsigned next_val;
  unsigned call_dst;
  uint64_t frame_base;    /* Guest address of this frame's logical base */
  uint64_t entry_sp;      /* Saved guest_sp restored when the frame exits */
  uint64_t outgoing_stack;/* Bytes of caller argument block below entry_sp */
  uint64_t *args;
  size_t nargs, args_cap;
  uint64_t *scratch;
  size_t nscratch, scratch_cap;
  AirVmSlot *slots;
  size_t nslots, slots_cap;
  uint8_t is_try_frame;   /* Marked when AIR_WASM_TRY registers a pad */
  uint64_t try_pad_addr;
  /* SysV variadic traversal state (AIR_SYSV_VA_START). */
  uint64_t va_reg_save;   /* Guest address of the 176-byte register image */
  unsigned va_gp, va_sse, va_stack;
  /* Aggregate return: caller's padded result home for AIR_RET lanes. */
  uint64_t sret_dst;
  /* Modeled physical register file and its addressable homes (npins). */
  uint64_t pin_words[32];
  uint64_t pin_homes;     /* Guest address of npins 8-byte homes, 0 if none */
} AirVmFrame;

static size_t align_up(size_t val, size_t align) {
  if (align <= 1) return val;
  size_t rem = val % align;
  return rem ? val + (align - rem) : val;
}

/* Record a human-readable reason for the current failure. */
static void vm_diag(AirBcVm *vm, const char *fmt, ...) {
  if (!vm) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(vm->diagnostic, sizeof vm->diagnostic, fmt, ap);
  va_end(ap);
}

const char *air_vm_diagnostic(const AirBcVm *vm) {
  return vm ? vm->diagnostic : "";
}

static int range_ok(size_t mem_size, uint64_t addr, size_t len) {
  if (addr > mem_size) return 0;
  return len <= mem_size - (size_t)addr;
}

/* Little-endian scalar access. On little-endian hosts a direct memcpy is a
 * single load/store instead of the per-byte shift/or loop that dominated the
 * memory-heavy profile; big-endian hosts keep the portable loop. */
static uint64_t read_le(const uint8_t *p, unsigned width) {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
  switch (width) {
  case 1: return p[0];
  case 2: { uint16_t v; memcpy(&v, p, sizeof v); return v; }
  case 4: { uint32_t v; memcpy(&v, p, sizeof v); return v; }
  case 8: { uint64_t v; memcpy(&v, p, sizeof v); return v; }
  default: break;
  }
#endif
  uint64_t v = 0;
  for (unsigned i = 0; i < width; ++i)
    v |= (uint64_t)p[i] << (8u * i);
  return v;
}

static void write_le(uint8_t *p, unsigned width, uint64_t v) {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
  switch (width) {
  case 1: p[0] = (uint8_t)v; return;
  case 2: { uint16_t x = (uint16_t)v; memcpy(p, &x, sizeof x); return; }
  case 4: { uint32_t x = (uint32_t)v; memcpy(p, &x, sizeof x); return; }
  case 8: { uint64_t x = v; memcpy(p, &x, sizeof x); return; }
  default: break;
  }
#endif
  for (unsigned i = 0; i < width; ++i)
    p[i] = (uint8_t)(v >> (8u * i));
}

static uint64_t sign_extend(uint64_t v, unsigned width) {
  switch (width) {
  case 1: return (uint64_t)(int64_t)(int8_t)v;
  case 2: return (uint64_t)(int64_t)(int16_t)v;
  case 4: return (uint64_t)(int64_t)(int32_t)v;
  default: return v;
  }
}

static uint64_t mask_width(uint64_t v, unsigned width) {
  switch (width) {
  case 1: return v & 0xffu;
  case 2: return v & 0xffffu;
  case 4: return v & 0xffffffffu;
  default: return v;
  }
}

static double bits_to_f64(uint64_t bits) {
  double d;
  memcpy(&d, &bits, sizeof d);
  return d;
}

static uint64_t f64_to_bits(double d) {
  uint64_t bits;
  memcpy(&bits, &d, sizeof bits);
  return bits;
}

static float bits_to_f32(uint64_t bits) {
  uint32_t u = (uint32_t)bits;
  float f;
  memcpy(&f, &u, sizeof f);
  return f;
}

static uint64_t f32_to_bits(float f) {
  uint32_t u;
  memcpy(&u, &f, sizeof u);
  return (uint64_t)u;
}

/* Saturating float-to-integer conversions matching AIR contract (NaN -> 0). */
static uint64_t f64_to_i64_sat(double d) {
  if (isnan(d)) return 0;
  if (d >= 9223372036854775808.0) return (uint64_t)INT64_MAX;
  if (d <= -9223372036854775808.0) return (uint64_t)INT64_MIN;
  return (uint64_t)(int64_t)d;
}

static uint64_t f64_to_u64_sat(double d) {
  if (isnan(d) || d <= 0.0) return 0;
  if (d >= 18446744073709551616.0) return UINT64_MAX;
  return (uint64_t)d;
}

static uint64_t vm_umulhi(uint64_t a, uint64_t b) {
#if defined(__SIZEOF_INT128__)
  return (uint64_t)(((unsigned __int128)a * (unsigned __int128)b) >> 64);
#else
  uint64_t a0 = (uint32_t)a, a1 = a >> 32;
  uint64_t b0 = (uint32_t)b, b1 = b >> 32;
  uint64_t p00 = a0 * b0;
  uint64_t p01 = a0 * b1;
  uint64_t p10 = a1 * b0;
  uint64_t p11 = a1 * b1;
  uint64_t mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
  return p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
#endif
}

static unsigned vm_ctz64(uint64_t v, unsigned bytes) {
  unsigned bits = bytes * 8u;
  if (bytes == 2) v &= 0xffffu;
  else if (bytes == 4) v &= 0xffffffffu;
  if (!v) return bits;
  unsigned n = 0;
  while ((v & 1u) == 0u && n < bits) {
    v >>= 1;
    ++n;
  }
  return n;
}

static unsigned vm_bsr(uint64_t v, unsigned bits) {
  if (bits == 32) v &= 0xffffffffu;
  if (!v) return 0;
  unsigned idx = bits - 1u;
  while (idx > 0 && ((v >> idx) & 1u) == 0u) --idx;
  return idx;
}

static uint64_t vm_crc32c(uint64_t acc, uint64_t input, unsigned bytes) {
  uint32_t crc = (uint32_t)acc;
  for (unsigned i = 0; i < bytes; ++i) {
    crc ^= (uint32_t)((input >> (8u * i)) & 0xffu);
    for (int b = 0; b < 8; ++b)
      crc = (crc & 1u) ? ((crc >> 1) ^ 0x82f63b78u) : (crc >> 1);
  }
  return (uint64_t)crc;
}

static uint64_t vm_eval_bmi(unsigned mode, uint64_t data, uint64_t ctrl) {
  unsigned width = air_x64_bmi_width(mode);
  unsigned op = air_x64_bmi_operation(mode);
  uint64_t wmask = (width == 4) ? 0xffffffffu : UINT64_MAX;
  uint64_t a = data & wmask;
  uint64_t b = ctrl & wmask;
  switch (op) {
  case AIR_BMI_TZCNT:
    return vm_ctz64(a, width);
  case AIR_BMI_BEXTR: {
    unsigned start = (unsigned)(b & 0xffu);
    unsigned len = (unsigned)((b >> 8) & 0xffu);
    if (start >= width * 8u || len == 0) return 0;
    if (len >= width * 8u) return a >> start;
    return (a >> start) & ((UINT64_C(1) << len) - 1u);
  }
  case AIR_BMI_BZHI: {
    unsigned idx = (unsigned)(b & 0xffu);
    if (idx >= width * 8u) return a;
    if (idx == 0) return 0;
    return a & ((UINT64_C(1) << idx) - 1u);
  }
  case AIR_BMI_PDEP: {
    uint64_t res = 0, bit = 1;
    for (unsigned i = 0; i < width * 8u; ++i) {
      if ((b >> i) & 1u) {
        if (a & bit) res |= (UINT64_C(1) << i);
        bit <<= 1;
      }
    }
    return res;
  }
  case AIR_BMI_PEXT: {
    uint64_t res = 0;
    unsigned k = 0;
    for (unsigned i = 0; i < width * 8u; ++i) {
      if ((b >> i) & 1u) {
        if ((a >> i) & 1u) res |= (UINT64_C(1) << k);
        ++k;
      }
    }
    return res;
  }
  default: return 0;
  }
}

static int vm_eval_fcmp_f64(AirCc cc, double a, double b) {
  switch (cc) {
  case AIR_CC_EQ: return a == b;
  case AIR_CC_NE: return a != b;
  case AIR_CC_SLT: case AIR_CC_ULT: return a < b;
  case AIR_CC_SLE: case AIR_CC_ULE: return a <= b;
  case AIR_CC_SGT: case AIR_CC_UGT: return a > b;
  case AIR_CC_SGE: case AIR_CC_UGE: return a >= b;
  default: return 0;
  }
}

static int vm_eval_fcmp_f32(AirCc cc, float a, float b) {
  return vm_eval_fcmp_f64(cc, (double)a, (double)b);
}

static uint64_t vm_eval_icmp(AirCc cc, uint64_t a, uint64_t b) {
  return air_fold_icmp(cc, a, b);
}

/* Portable 16-byte memory forms matching the x64 SSE2 semantics. */
static void vm_v128_bin(unsigned aux, const uint8_t *lhs, const uint8_t *rhs,
                        uint8_t *dst) {
  for (unsigned i = 0; i < 16; ++i) {
    switch (aux) {
    case AIR_VEC_AND: dst[i] = (uint8_t)(lhs[i] & rhs[i]); break;
    case AIR_VEC_OR:  dst[i] = (uint8_t)(lhs[i] | rhs[i]); break;
    default:          dst[i] = (uint8_t)(lhs[i] ^ rhs[i]); break;
    }
  }
}

static void vm_vec_lane(unsigned aux, unsigned width, unsigned bytes,
                        const uint8_t *base, const uint8_t *rhs, uint8_t *dst) {
  unsigned lane = aux & ~(unsigned)AIR_LANE_ACCUMULATE;
  uint64_t mask = width == 8 ? ~UINT64_C(0) : (UINT64_C(1) << (width * 8)) - 1;
  for (unsigned off = 0; off < bytes; off += width) {
    uint64_t x = 0, y = 0, r;
    memcpy(&x, base + off, width);
    memcpy(&y, rhs + off, width);
    switch (lane) {
    case AIR_LANE_AND: r = x & y; break;
    case AIR_LANE_ANDN: r = (~x) & y; break;
    case AIR_LANE_OR:  r = x | y; break;
    case AIR_LANE_XOR: r = x ^ y; break;
    case AIR_LANE_ADD: r = (x + y) & mask; break;
    case AIR_LANE_SUB: r = (x - y) & mask; break;
    case AIR_LANE_SUBUS: r = x > y ? ((x - y) & mask) : 0; break;
    case AIR_LANE_FADD: case AIR_LANE_FSUB:
    case AIR_LANE_FMUL: case AIR_LANE_FDIV: {
      if (width == 4) {
        float fx, fy, fr;
        memcpy(&fx, base + off, 4);
        memcpy(&fy, rhs + off, 4);
        fr = lane == AIR_LANE_FADD ? fx + fy : lane == AIR_LANE_FSUB ? fx - fy
           : lane == AIR_LANE_FMUL ? fx * fy : fx / fy;
        memcpy(dst + off, &fr, 4);
      } else {
        double dx, dy, dr;
        memcpy(&dx, base + off, 8);
        memcpy(&dy, rhs + off, 8);
        dr = lane == AIR_LANE_FADD ? dx + dy : lane == AIR_LANE_FSUB ? dx - dy
           : lane == AIR_LANE_FMUL ? dx * dy : dx / dy;
        memcpy(dst + off, &dr, 8);
      }
      continue;
    }
    case AIR_LANE_CMPEQ:
      r = (x == y) ? mask : 0;
      break;
    case AIR_LANE_CMPSGE:
    case AIR_LANE_CMPSGT: {
      unsigned sh = 64 - width * 8;
      int64_t sx = (int64_t)(x << sh) >> sh, sy = (int64_t)(y << sh) >> sh;
      int ok = lane == AIR_LANE_CMPSGE ? (sx >= sy) : (sx > sy);
      r = ok ? mask : 0;
      break;
    }
    case AIR_LANE_MIN_S:
    case AIR_LANE_MAX_S: {
      unsigned sh = 64 - width * 8;
      int64_t sx = (int64_t)(x << sh) >> sh, sy = (int64_t)(y << sh) >> sh;
      r = (uint64_t)(lane == AIR_LANE_MIN_S ? (sx < sy ? sx : sy)
                                           : (sx > sy ? sx : sy));
      break;
    }
    default:
      r = lane == AIR_LANE_MIN_U ? (x < y ? x : y) : (x > y ? x : y);
      break;
    }
    memcpy(dst + off, &r, width);
  }
}

static void vm_v128_lane(unsigned aux, unsigned width, const uint8_t *base,
                         const uint8_t *rhs, uint8_t *dst) {
  vm_vec_lane(aux, width, 16, base, rhs, dst);
}

static void vm_v256_lane(unsigned aux, unsigned width, const uint8_t *base,
                         const uint8_t *rhs, uint8_t *dst) {
  vm_vec_lane(aux, width, 32, base, rhs, dst);
}

static void vm_v128_cmp(unsigned aux, const uint8_t *lhs, const uint8_t *rhs,
                        uint8_t *dst) {
  unsigned lane = aux == 9 ? 8u : (1u << (aux % 3u)); /* 1, 2, 4 or 8 bytes */
  for (unsigned off = 0; off < 16; off += lane) {
    int take;
    if (aux < 3 || aux == 9) {
      take = memcmp(lhs + off, rhs + off, lane) == 0;
    } else if (aux < 6) {
      int64_t a = (int64_t)sign_extend(read_le(lhs + off, lane), lane);
      int64_t b = (int64_t)sign_extend(read_le(rhs + off, lane), lane);
      take = a >= b;
    } else {
      int64_t a = (int64_t)sign_extend(read_le(lhs + off, lane), lane);
      int64_t b = (int64_t)sign_extend(read_le(rhs + off, lane), lane);
      take = a > b;
    }
    memset(dst + off, take ? 0xff : 0, lane);
  }
}

static uint64_t vm_v128_movemask(const uint8_t *src) {
  uint64_t mask = 0;
  for (unsigned i = 0; i < 16; ++i)
    mask |= (uint64_t)((src[i] >> 7) & 1u) << i;
  return mask;
}

static void vm_v128_shr_bytes(unsigned bytes, const uint8_t *src, uint8_t *dst) {
  for (unsigned i = 0; i < 16; ++i)
    dst[i] = (i + bytes < 16) ? src[i + bytes] : 0;
}

int air_vm_host_supports_jit(void) {
#if defined(__EMSCRIPTEN__) || defined(__wasm__) || defined(__wasm32__) || defined(__wasm64__)
  return 0;
#elif defined(__x86_64__) || defined(_M_X64) || \
      defined(__aarch64__) || defined(_M_ARM64) || \
      (defined(__riscv) && __riscv_xlen == 64) || \
      defined(__s390x__) || \
      defined(__e2k__)
  return 1;
#else
  return 0;
#endif
}

/* Built-in Posit32/Posit64 host-FFI wrappers so guest code can invoke exact
 * posit arithmetic through the import table as well as direct C API calls. */
static AirInterpretStatus host_posit32_add(AirBcVm *vm, void *ctx, const uint64_t *a, size_t n, uint64_t *r) {
  (void)vm; (void)ctx;
  if (n < 2) return AIR_INTERPRET_INVALID;
  *r = (uint64_t)air_posit32_add((uint32_t)a[0], (uint32_t)a[1]);
  return AIR_INTERPRET_OK;
}
static AirInterpretStatus host_posit32_sub(AirBcVm *vm, void *ctx, const uint64_t *a, size_t n, uint64_t *r) {
  (void)vm; (void)ctx;
  if (n < 2) return AIR_INTERPRET_INVALID;
  *r = (uint64_t)air_posit32_sub((uint32_t)a[0], (uint32_t)a[1]);
  return AIR_INTERPRET_OK;
}
static AirInterpretStatus host_posit32_mul(AirBcVm *vm, void *ctx, const uint64_t *a, size_t n, uint64_t *r) {
  (void)vm; (void)ctx;
  if (n < 2) return AIR_INTERPRET_INVALID;
  *r = (uint64_t)air_posit32_mul((uint32_t)a[0], (uint32_t)a[1]);
  return AIR_INTERPRET_OK;
}
static AirInterpretStatus host_posit32_div(AirBcVm *vm, void *ctx, const uint64_t *a, size_t n, uint64_t *r) {
  (void)vm; (void)ctx;
  if (n < 2) return AIR_INTERPRET_INVALID;
  *r = (uint64_t)air_posit32_div((uint32_t)a[0], (uint32_t)a[1]);
  return AIR_INTERPRET_OK;
}
static AirInterpretStatus host_posit64_add(AirBcVm *vm, void *ctx, const uint64_t *a, size_t n, uint64_t *r) {
  (void)vm; (void)ctx;
  if (n < 2) return AIR_INTERPRET_INVALID;
  *r = air_posit64_add(a[0], a[1]);
  return AIR_INTERPRET_OK;
}
static AirInterpretStatus host_posit64_sub(AirBcVm *vm, void *ctx, const uint64_t *a, size_t n, uint64_t *r) {
  (void)vm; (void)ctx;
  if (n < 2) return AIR_INTERPRET_INVALID;
  *r = air_posit64_sub(a[0], a[1]);
  return AIR_INTERPRET_OK;
}
static AirInterpretStatus host_posit64_mul(AirBcVm *vm, void *ctx, const uint64_t *a, size_t n, uint64_t *r) {
  (void)vm; (void)ctx;
  if (n < 2) return AIR_INTERPRET_INVALID;
  *r = air_posit64_mul(a[0], a[1]);
  return AIR_INTERPRET_OK;
}
static AirInterpretStatus host_posit64_div(AirBcVm *vm, void *ctx, const uint64_t *a, size_t n, uint64_t *r) {
  (void)vm; (void)ctx;
  if (n < 2) return AIR_INTERPRET_INVALID;
  *r = air_posit64_div(a[0], a[1]);
  return AIR_INTERPRET_OK;
}

uint32_t air_vm_posit32_add(uint32_t a, uint32_t b) { return air_posit32_add(a, b); }
uint32_t air_vm_posit32_sub(uint32_t a, uint32_t b) { return air_posit32_sub(a, b); }
uint32_t air_vm_posit32_mul(uint32_t a, uint32_t b) { return air_posit32_mul(a, b); }
uint32_t air_vm_posit32_div(uint32_t a, uint32_t b) { return air_posit32_div(a, b); }
uint64_t air_vm_posit64_add(uint64_t a, uint64_t b) { return air_posit64_add(a, b); }
uint64_t air_vm_posit64_sub(uint64_t a, uint64_t b) { return air_posit64_sub(a, b); }
uint64_t air_vm_posit64_mul(uint64_t a, uint64_t b) { return air_posit64_mul(a, b); }
uint64_t air_vm_posit64_div(uint64_t a, uint64_t b) { return air_posit64_div(a, b); }

/* Drop a frame's logical state but keep its buffers for reuse at this depth. */
static void frame_clear(AirVmFrame *fr) {
  fr->fn_idx = 0;
  fr->block_idx = 0;
  fr->next_val = 0;
  fr->call_dst = 0;
  fr->frame_base = 0;
  fr->entry_sp = 0;
  fr->outgoing_stack = 0;
  fr->nargs = 0;
  fr->nscratch = 0;
  fr->nslots = 0;
  fr->is_try_frame = 0;
  fr->try_pad_addr = 0;
  fr->va_reg_save = 0;
  fr->va_gp = fr->va_sse = fr->va_stack = 0;
  fr->sret_dst = 0;
  fr->pin_homes = 0;
  memset(fr->pin_words, 0, sizeof fr->pin_words);
}

/* Release a frame's owned buffers (VM teardown only). */
static void frame_release(AirVmFrame *fr) {
  free(fr->args);
  free(fr->scratch);
  free(fr->slots);
  memset(fr, 0, sizeof *fr);
}

static void jmpbuf_clear(AirVmJmpBuf *jb) {
  free(jb->slots);
  memset(jb, 0, sizeof *jb);
}

static char *dup_cstr(const char *s) {
  if (!s) return NULL;
  size_t len = strlen(s);
  char *copy = malloc(len + 1u);
  if (copy) memcpy(copy, s, len + 1u);
  return copy;
}

/* ---- Shared state, locks and blocking primitives --------------------- */

#if defined(__GNUC__) || defined(__clang__)
#define VM_ATOMIC_ADD(p, v) __atomic_add_fetch((p), (v), __ATOMIC_SEQ_CST)
#define VM_ATOMIC_SUB(p, v) __atomic_sub_fetch((p), (v), __ATOMIC_SEQ_CST)
#define VM_ATOMIC_LOAD(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#else
#define VM_ATOMIC_ADD(p, v) ((*(p)) += (v))
#define VM_ATOMIC_SUB(p, v) ((*(p)) -= (v))
#define VM_ATOMIC_LOAD(p) (*(p))
#endif

static void vm_heap_lock(AirBcVm *vm) {
  /* Unconditional: the number of attached threads can change while a heap
   * operation is in flight.  Keying the lock on a live count let a 2 -> 1
   * transition skip the unlock (leaking a held mutex) and a 1 -> 2
   * transition run unlocked against a locked peer. */
  vm_lock((AirVmLock *)vm->shared->alloc_lock);
}
static void vm_heap_unlock(AirBcVm *vm) {
  vm_unlock((AirVmLock *)vm->shared->alloc_lock);
}

static void vm_refresh_shared(AirBcVm *vm) {
  AirVmShared *sh = vm->shared;
  vm->mem_base = sh->mem_base;
  vm->mem_size = sh->mem_size;
  vm->heap_base = sh->heap_base;
  vm->heap_limit = sh->heap_limit;
  vm->stack_bytes = sh->stack_bytes;
  vm->func_table = sh->func_table;
  vm->nfuncs = sh->nfuncs;
  vm->imports = sh->imports;
  vm->nimports = sh->nimports;
  vm->code_base = sh->code_base;
  vm->data_bases = sh->data_bases;
  vm->ndata = sh->ndata;
}

static AirInterpretStatus shared_register_import(AirVmShared *sh,
                                                 const char *name,
                                                 AirVmHostFn fn,
                                                 void *user_ctx,
                                                 unsigned *idx_out) {
  if (!sh || !name || !fn) return AIR_INTERPRET_INVALID;
  for (size_t i = 0; i < sh->nimports; ++i) {
    if (sh->imports[i].name && !strcmp(sh->imports[i].name, name)) {
      sh->imports[i].fn = fn;
      sh->imports[i].user_ctx = user_ctx;
      if (idx_out) *idx_out = (unsigned)i;
      return AIR_INTERPRET_OK;
    }
  }
  if (sh->nimports == sh->import_cap) {
    size_t next_cap = sh->import_cap ? sh->import_cap * 2u : 16u;
    AirVmHostImport *next = realloc(sh->imports, next_cap * sizeof *next);
    if (!next) return AIR_INTERPRET_NO_MEMORY;
    sh->imports = next;
    sh->import_cap = next_cap;
  }
  char *copy = dup_cstr(name);
  if (!copy) return AIR_INTERPRET_NO_MEMORY;
  sh->imports[sh->nimports] = (AirVmHostImport){.name=copy, .fn=fn, .user_ctx=user_ctx};
  if (idx_out) *idx_out = (unsigned)sh->nimports;
  ++sh->nimports;
  return AIR_INTERPRET_OK;
}

#if AIR_VM_HAVE_THREADS
/* Record that this thread uses a blocking object; the reference is dropped
 * when the thread handle is freed. Called with sync_lock held. */
static void vm_sync_ref_locked(AirBcVm *vm, AirVmSync *sync) {
  AirVmSync **refs = (AirVmSync **)vm->sync_refs;
  for (size_t i = 0; i < vm->nsync_refs; ++i)
    if (refs[i] == sync) return;
  if (vm->nsync_refs == vm->sync_refs_cap) {
    size_t next = vm->sync_refs_cap ? vm->sync_refs_cap * 2u : 8u;
    AirVmSync **grown = realloc(vm->sync_refs, next * sizeof *grown);
    if (!grown) return; /* best effort: object then lives until address space exit */
    vm->sync_refs = grown;
    vm->sync_refs_cap = next;
    refs = grown;
  }
  refs[vm->nsync_refs++] = sync;
  ++sync->users;
}
#endif

/* Find (or create) the host mutex/condition pair for a guest address. */
static AirVmSync *vm_sync_find(AirBcVm *vm, uint64_t addr, int create) {
#if !AIR_VM_HAVE_THREADS
  (void)vm; (void)addr; (void)create;
  return NULL;
#else
  AirVmShared *sh = vm->shared;
  vm_lock((AirVmLock *)sh->sync_lock);
  AirVmSync **table = (AirVmSync **)sh->sync_table;
  for (size_t i = 0; i < sh->nsync; ++i)
    if (table[i]->addr == addr) {
      AirVmSync *found = table[i];
      vm_sync_ref_locked(vm, found);
      vm_unlock((AirVmLock *)sh->sync_lock);
      return found;
    }
  if (!create) {
    vm_unlock((AirVmLock *)sh->sync_lock);
    return NULL;
  }
  if (sh->nsync == sh->sync_cap) {
    size_t next = sh->sync_cap ? sh->sync_cap * 2u : 16u;
    AirVmSync **grown = realloc(sh->sync_table, next * sizeof *grown);
    if (!grown) {
      vm_unlock((AirVmLock *)sh->sync_lock);
      return NULL;
    }
    sh->sync_table = grown;
    sh->sync_cap = next;
    table = (AirVmSync **)sh->sync_table;
  }
  AirVmSync *fresh = calloc(1, sizeof *fresh);
  if (!fresh) {
    vm_unlock((AirVmLock *)sh->sync_lock);
    return NULL;
  }
  fresh->addr = addr;
  vm_mutex_init(&fresh->mutex);
  vm_cond_init(&fresh->cond);
  table[sh->nsync++] = fresh;
  vm_sync_ref_locked(vm, fresh);
  vm_unlock((AirVmLock *)sh->sync_lock);
  return fresh;
#endif
}

/* Drop this thread's references to blocking objects. Objects no longer used
 * by any live thread are destroyed and removed from the shared table, so a
 * long-running address space does not accumulate them until shutdown. */
static void vm_sync_prune(AirBcVm *vm) {
#if AIR_VM_HAVE_THREADS
  AirVmShared *sh = vm->shared;
  AirVmSync **refs = (AirVmSync **)vm->sync_refs;
  for (size_t i = 0; i < vm->nsync_refs; ++i) {
    AirVmSync *sync = refs[i];
    vm_lock((AirVmLock *)sh->sync_lock);
    if (sync->users) --sync->users;
    if (!sync->users) {
      AirVmSync **table = (AirVmSync **)sh->sync_table;
      for (size_t j = 0; j < sh->nsync; ++j)
        if (table[j] == sync) { table[j] = table[--sh->nsync]; break; }
      vm_mutex_destroy(&sync->mutex);
      vm_cond_destroy(&sync->cond);
      free(sync);
    }
    vm_unlock((AirVmLock *)sh->sync_lock);
  }
#endif
  free(vm->sync_refs);
  vm->sync_refs = NULL;
  vm->nsync_refs = 0;
  vm->sync_refs_cap = 0;
}

static void vm_sync_destroy_all(AirVmShared *sh) {
#if AIR_VM_HAVE_THREADS
  AirVmSync **table = (AirVmSync **)sh->sync_table;
  for (size_t i = 0; i < sh->nsync; ++i) {
    vm_mutex_destroy(&table[i]->mutex);
    vm_cond_destroy(&table[i]->cond);
    free(table[i]);
  }
#endif
  free(sh->sync_table);
  sh->sync_table = NULL;
  sh->nsync = sh->sync_cap = 0;
}

static AirInterpretStatus host_futex_wait(AirBcVm *vm, void *ctx,
                                          const uint64_t *args, size_t argc,
                                          uint64_t *result) {
  (void)ctx;
  if (argc < 2) return AIR_INTERPRET_INVALID;
#if !AIR_VM_HAVE_THREADS
  (void)vm; (void)args;
  return AIR_INTERPRET_UNSUPPORTED;
#else
  uint64_t word = 0;
  AirInterpretStatus st = air_vm_load_scalar(vm, args[0], 4, 0, 0, &word);
  if (st != AIR_INTERPRET_OK) return st;
  if ((uint32_t)word != (uint32_t)args[1]) { *result = 1; return AIR_INTERPRET_OK; }
  AirVmSync *sync = vm_sync_find(vm, args[0], 1);
  if (!sync) return AIR_INTERPRET_NO_MEMORY;
  vm_mutex_lock(&sync->mutex);
  st = air_vm_load_scalar(vm, args[0], 4, 0, 0, &word);
  if (st == AIR_INTERPRET_OK && (uint32_t)word == (uint32_t)args[1])
    vm_cond_wait(&sync->cond, &sync->mutex);
  vm_mutex_unlock(&sync->mutex);
  *result = 0;
  return st;
#endif
}

static AirInterpretStatus host_futex_wake(AirBcVm *vm, void *ctx,
                                          const uint64_t *args, size_t argc,
                                          uint64_t *result) {
  (void)ctx;
  *result = 0;
  if (argc < 1) return AIR_INTERPRET_INVALID;
#if !AIR_VM_HAVE_THREADS
  (void)vm; (void)args;
  return AIR_INTERPRET_UNSUPPORTED;
#else
  AirVmSync *sync = vm_sync_find(vm, args[0], 0);
  if (!sync) return AIR_INTERPRET_OK;
  unsigned count = argc > 1 && args[1] ? (unsigned)args[1] : 1u;
  vm_mutex_lock(&sync->mutex);
  if (count == 1u) { vm_cond_signal(&sync->cond); *result = 1; }
  else { vm_cond_broadcast(&sync->cond); *result = count; }
  vm_mutex_unlock(&sync->mutex);
  return AIR_INTERPRET_OK;
#endif
}

static AirInterpretStatus host_mutex_lock(AirBcVm *vm, void *ctx,
                                          const uint64_t *args, size_t argc,
                                          uint64_t *result) {
  (void)ctx;
  if (argc < 1) return AIR_INTERPRET_INVALID;
#if !AIR_VM_HAVE_THREADS
  (void)vm; (void)args;
  return AIR_INTERPRET_UNSUPPORTED;
#else
  AirVmSync *sync = vm_sync_find(vm, args[0], 1);
  if (!sync) return AIR_INTERPRET_NO_MEMORY;
  int try_only = argc > 1 && args[1];
  if (try_only) {
    *result = vm_mutex_trylock(&sync->mutex) ? 0u : 1u;
  } else {
    vm_mutex_lock(&sync->mutex);
    *result = 0;
  }
  return AIR_INTERPRET_OK;
#endif
}

static AirInterpretStatus host_mutex_unlock(AirBcVm *vm, void *ctx,
                                            const uint64_t *args, size_t argc,
                                            uint64_t *result) {
  (void)ctx;
  *result = 0;
  if (argc < 1) return AIR_INTERPRET_INVALID;
#if !AIR_VM_HAVE_THREADS
  (void)vm; (void)args;
  return AIR_INTERPRET_UNSUPPORTED;
#else
  AirVmSync *sync = vm_sync_find(vm, args[0], 0);
  if (sync) vm_mutex_unlock(&sync->mutex);
  return AIR_INTERPRET_OK;
#endif
}

static AirInterpretStatus host_cond_wait(AirBcVm *vm, void *ctx,
                                         const uint64_t *args, size_t argc,
                                         uint64_t *result) {
  (void)ctx;
  *result = 0;
  if (argc < 2) return AIR_INTERPRET_INVALID;
#if !AIR_VM_HAVE_THREADS
  (void)vm; (void)args;
  return AIR_INTERPRET_UNSUPPORTED;
#else
  AirVmSync *cond = vm_sync_find(vm, args[0], 1);
  AirVmSync *mutex = vm_sync_find(vm, args[1], 1);
  if (!cond || !mutex) return AIR_INTERPRET_NO_MEMORY;
  /* Hold the condition's own mutex across the handshake so a signaler
   * cannot fire between releasing the guest mutex and blocking. */
  vm_mutex_lock(&cond->mutex);
  vm_mutex_unlock(&mutex->mutex);
  vm_cond_wait(&cond->cond, &cond->mutex);
  /* Release the condition mutex before re-acquiring the guest mutex.
   * host_cond_signal() takes cond->mutex while its caller holds the guest
   * mutex; holding both in the opposite order here deadlocks.  The predicate
   * is re-checked by the caller under the guest mutex, so no wakeup is lost. */
  vm_mutex_unlock(&cond->mutex);
  vm_mutex_lock(&mutex->mutex);
  return AIR_INTERPRET_OK;
#endif
}

static AirInterpretStatus host_cond_signal(AirBcVm *vm, void *ctx,
                                           const uint64_t *args, size_t argc,
                                           uint64_t *result, int broadcast) {
  (void)ctx;
  *result = 0;
  if (argc < 1) return AIR_INTERPRET_INVALID;
#if !AIR_VM_HAVE_THREADS
  (void)vm; (void)args; (void)broadcast;
  return AIR_INTERPRET_UNSUPPORTED;
#else
  AirVmSync *cond = vm_sync_find(vm, args[0], 0);
  if (!cond) return AIR_INTERPRET_OK;
  vm_mutex_lock(&cond->mutex);
  if (broadcast) vm_cond_broadcast(&cond->cond);
  else vm_cond_signal(&cond->cond);
  vm_mutex_unlock(&cond->mutex);
  return AIR_INTERPRET_OK;
#endif
}

static AirInterpretStatus host_cond_signal_fn(AirBcVm *vm, void *ctx,
                                              const uint64_t *args, size_t argc,
                                              uint64_t *result) {
  return host_cond_signal(vm, ctx, args, argc, result, 0);
}
static AirInterpretStatus host_cond_broadcast_fn(AirBcVm *vm, void *ctx,
                                                 const uint64_t *args, size_t argc,
                                                 uint64_t *result) {
  return host_cond_signal(vm, ctx, args, argc, result, 1);
}

static AirInterpretStatus host_thread_yield(AirBcVm *vm, void *ctx,
                                            const uint64_t *args, size_t argc,
                                            uint64_t *result) {
  (void)vm; (void)ctx; (void)args; (void)argc;
  vm_thread_yield();
  *result = 0;
  return AIR_INTERPRET_OK;
}

AirVmShared *air_vm_shared_create(const AirVmConfig *config, AirInterpretStatus *error) {
  if (error) *error = AIR_INTERPRET_OK;
  size_t mem_bytes = (config && config->mem_bytes) ? config->mem_bytes : AIR_VM_DEFAULT_MEM_BYTES;
  size_t stack_bytes = (config && config->stack_bytes) ? config->stack_bytes : AIR_VM_DEFAULT_STACK_BYTES;

  /* Reserve room for guest NULL guard (16 bytes) and at least one alloc header. */
  if (mem_bytes < 4096u || stack_bytes >= mem_bytes - 2048u) {
    if (error) *error = AIR_INTERPRET_INVALID;
    return NULL;
  }

  AirVmShared *sh = calloc(1, sizeof *sh);
  if (!sh) {
    if (error) *error = AIR_INTERPRET_NO_MEMORY;
    return NULL;
  }
  sh->mem_base = calloc(mem_bytes, 1);
  sh->alloc_lock = calloc(1, sizeof(AirVmLock));
  sh->sync_lock = calloc(1, sizeof(AirVmLock));
  sh->atomic_locks = calloc(AIR_VM_ATOMIC_STRIPES, sizeof(AirVmLock));
  sh->jit_lock = calloc(1, sizeof(AirVmLock));
  if (!sh->mem_base || !sh->alloc_lock || !sh->sync_lock || !sh->atomic_locks ||
      !sh->jit_lock) {
    free(sh->mem_base); free(sh->alloc_lock); free(sh->sync_lock);
    free(sh->atomic_locks); free(sh->jit_lock); free(sh);
    if (error) *error = AIR_INTERPRET_NO_MEMORY;
    return NULL;
  }
  vm_lock_init((AirVmLock *)sh->alloc_lock);
  vm_lock_init((AirVmLock *)sh->sync_lock);
  vm_lock_init((AirVmLock *)sh->jit_lock);
  for (unsigned i = 0; i < AIR_VM_ATOMIC_STRIPES; ++i)
    vm_lock_init(&((AirVmLock *)sh->atomic_locks)[i]);

  sh->mem_size = mem_bytes;
  sh->stack_bytes = stack_bytes;
  sh->heap_base = 16u; /* Address 0 is reserved as guest NULL */
  sh->heap_top = sh->heap_base;
  sh->heap_limit = mem_bytes - stack_bytes;
  sh->heap_ceiling = sh->heap_limit;
  sh->free_head = SIZE_MAX; /* No free guest blocks yet */
  sh->refcount = 1;
  sh->nthreads = 0;
  sh->jit_free = config ? config->jit_free : NULL;
  sh->jit_ctx = config ? config->jit_ctx : NULL;

  /* Pre-register exact posit32/posit64 arithmetic intrinsics and the
   * blocking primitives available to multi-threaded guests. A failed
   * registration leaves the address space incomplete, so propagate it. */
  static const struct { const char *name; AirVmHostFn fn; } builtin_imports[] = {
    {"__air_posit32_add", host_posit32_add},
    {"__air_posit32_sub", host_posit32_sub},
    {"__air_posit32_mul", host_posit32_mul},
    {"__air_posit32_div", host_posit32_div},
    {"__air_posit64_add", host_posit64_add},
    {"__air_posit64_sub", host_posit64_sub},
    {"__air_posit64_mul", host_posit64_mul},
    {"__air_posit64_div", host_posit64_div},
    {"__air_futex_wait", host_futex_wait},
    {"__air_futex_wake", host_futex_wake},
    {"__air_mutex_lock", host_mutex_lock},
    {"__air_mutex_unlock", host_mutex_unlock},
    {"__air_cond_wait", host_cond_wait},
    {"__air_cond_signal", host_cond_signal_fn},
    {"__air_cond_broadcast", host_cond_broadcast_fn},
    {"__air_thread_yield", host_thread_yield},
  };
  for (size_t i = 0; i < sizeof builtin_imports / sizeof builtin_imports[0]; ++i) {
    AirInterpretStatus st = shared_register_import(
        sh, builtin_imports[i].name, builtin_imports[i].fn, NULL, NULL);
    if (st != AIR_INTERPRET_OK) {
      air_vm_shared_release(sh);
      if (error) *error = st;
      return NULL;
    }
  }
  return sh;
}

AirBcVm *air_vm_create_thread(AirVmShared *shared, const AirVmConfig *config,
                              AirInterpretStatus *error) {
  if (error) *error = AIR_INTERPRET_OK;
  if (!shared) {
    if (error) *error = AIR_INTERPRET_INVALID;
    return NULL;
  }
  unsigned max_depth = (config && config->max_depth) ? config->max_depth : AIR_VM_DEFAULT_MAX_DEPTH;
  AirBcVm *vm = calloc(1, sizeof *vm);
  if (!vm) {
    if (error) *error = AIR_INTERPRET_NO_MEMORY;
    return NULL;
  }
  vm->shared = shared;
  vm->frames = calloc(max_depth, sizeof(AirVmFrame));
  if (!vm->frames) {
    free(vm);
    if (error) *error = AIR_INTERPRET_NO_MEMORY;
    return NULL;
  }
  vm->max_depth = max_depth;
  vm->mode = config ? config->mode : AIR_VM_MODE_AUTO;
  vm->hot_threshold = (config && config->hot_threshold) ? config->hot_threshold
                                                        : AIR_VM_DEFAULT_HOT_THRESHOLD;
  vm->jit_compile = config ? config->jit_compile : NULL;
  vm->jit_free = config ? config->jit_free : NULL;
  vm->jit_ctx = config ? config->jit_ctx : NULL;
  /* The address space owns published code; adopt the first releaser given.
   * The pair is shared mutable state: publish it under jit_lock so two
   * attaching threads cannot interleave one thread's jit_free with another
   * thread's jit_ctx. */
  vm_lock((AirVmLock *)shared->jit_lock);
  if (!shared->jit_free && vm->jit_free) {
    shared->jit_free = vm->jit_free;
    shared->jit_ctx = vm->jit_ctx;
  }
  vm_unlock((AirVmLock *)shared->jit_lock);
  vm_refresh_shared(vm);

  unsigned slot = VM_ATOMIC_ADD(&shared->nthreads, 1u);
  if (slot == 1u) {
    /* Primary thread owns the top-down stack reservation. */
    vm->guest_sp = (uint64_t)shared->mem_size;
    vm->stack_floor = (uint64_t)shared->heap_limit;
  } else {
    /* Further threads get a private window carved below heap_limit, outside
     * the general heap so low guest data stays untouched. Windows are not
     * reclaimed until the address space is destroyed. */
    AirVmLock *heap_lock = (AirVmLock *)shared->alloc_lock;
    vm_lock(heap_lock);
    size_t carved = shared->stack_carved + shared->stack_bytes;
    int fits = carved <= shared->heap_limit - shared->heap_base;
    if (fits) {
      shared->stack_carved = carved;
      shared->heap_ceiling = shared->heap_limit - carved;
      memset(shared->mem_base + (shared->heap_limit - carved), 0, shared->stack_bytes);
    }
    vm_unlock(heap_lock);
    if (!fits) {
      VM_ATOMIC_SUB(&shared->nthreads, 1u);
      free(vm->frames);
      free(vm);
      if (error) *error = AIR_INTERPRET_MEMORY_BOUNDS;
      return NULL;
    }
    vm->guest_sp = (uint64_t)(shared->heap_limit - (carved - shared->stack_bytes));
    vm->stack_floor = (uint64_t)(shared->heap_limit - carved);
    vm->owns_stack_window = 1;
    vm->stack_carve_end = carved;
  }
  VM_ATOMIC_ADD(&shared->refcount, 1u);
  return vm;
}

AirBcVm *air_vm_create(const AirVmConfig *config, AirInterpretStatus *error) {
  AirVmShared *sh = air_vm_shared_create(config, error);
  if (!sh) return NULL;
  AirBcVm *vm = air_vm_create_thread(sh, config, error);
  air_vm_shared_release(sh); /* the thread handle keeps its own reference */
  return vm;
}

void air_vm_shared_release(AirVmShared *sh) {
  if (!sh) return;
  if (VM_ATOMIC_SUB(&sh->refcount, 1u) != 0u) return;
  vm_sync_destroy_all(sh);
  for (size_t i = 0; i < sh->nfuncs; ++i) {
    AirVmFuncEntry *e = &sh->func_table[i];
    if (e->jit_handle && sh->jit_free) sh->jit_free(sh->jit_ctx, e->jit_handle);
    free((void *)e->name);
    free(e->arg_types);
    free(e->arity);
  }
  free(sh->func_table);
  for (size_t i = 0; i < sh->nimports; ++i)
    free((void *)sh->imports[i].name);
  free(sh->imports);
  free(sh->data_bases);
  free(sh->tls_offsets);
  vm_lock_destroy((AirVmLock *)sh->alloc_lock);
  vm_lock_destroy((AirVmLock *)sh->sync_lock);
  vm_lock_destroy((AirVmLock *)sh->jit_lock);
  for (unsigned i = 0; i < AIR_VM_ATOMIC_STRIPES; ++i)
    vm_lock_destroy(&((AirVmLock *)sh->atomic_locks)[i]);
  free(sh->atomic_locks);
  free(sh->alloc_lock);
  free(sh->sync_lock);
  free(sh->jit_lock);
  free(sh->mem_base);
  free(sh);
}

void air_vm_free(AirBcVm *vm) {
  if (!vm) return;
  if (vm->thread_started) {
    /* Join so the OS thread can never use the handle after it is freed. */
    AirInterpretStatus st = air_vm_join(vm, NULL, NULL);
    (void)st;
    return;
  }
  if (vm->frames) {
    AirVmFrame *frames = (AirVmFrame *)vm->frames;
    /* Buffers are retained in depth slots after a frame pops, so release
     * every slot, not just the currently active depth. */
    for (unsigned d = 0; d < vm->max_depth; ++d)
      frame_release(&frames[d]);
    free(frames);
  }
  for (unsigned i = 0; i < AIR_VM_MAX_JMP_BUFS; ++i)
    jmpbuf_clear(&vm->jmp_bufs[i]);
  free(vm->thread_args);
  if (vm->owns_stack_window && vm->stack_carve_end) {
    /* Reclaim the window when it is the most recent carve (the usual
     * spawn/join nesting); out-of-order exits stay reserved. */
    AirVmLock *heap_lock = (AirVmLock *)vm->shared->alloc_lock;
    vm_lock(heap_lock);
    if (vm->shared->stack_carved == vm->stack_carve_end) {
      vm->shared->stack_carved -= vm->shared->stack_bytes;
      vm->shared->heap_ceiling += vm->shared->stack_bytes;
    }
    vm_unlock(heap_lock);
  }
  vm_sync_prune(vm);
  VM_ATOMIC_SUB(&vm->shared->nthreads, 1u);
  air_vm_shared_release(vm->shared);
  free(vm);
}

unsigned air_vm_thread_count(const AirBcVm *vm) {
  if (!vm || !vm->shared) return 0;
  return VM_ATOMIC_LOAD(&vm->shared->nthreads);
}

#if AIR_VM_HAVE_THREADS
#if AIR_VM_USE_PTHREAD
static void *vm_thread_main(void *opaque) {
  AirBcVm *vm = opaque;
  uint64_t result = 0, fuel_used = 0;
  vm->thread_status = air_vm_exec(vm, vm->thread_entry, vm->thread_args,
                                  vm->thread_argc, vm->thread_fuel, &result,
                                  &fuel_used);
  vm->thread_result = result;
  vm->thread_fuel_used = fuel_used;
  return NULL;
}
static int vm_thread_create(AirVmThread *t, void *(*fn)(void *), void *arg) {
  return pthread_create(t, NULL, fn, arg);
}
static int vm_thread_join(AirVmThread t) { return pthread_join(t, NULL); }
#else
static int vm_thread_main(void *opaque) {
  AirBcVm *vm = opaque;
  uint64_t result = 0, fuel_used = 0;
  vm->thread_status = air_vm_exec(vm, vm->thread_entry, vm->thread_args,
                                  vm->thread_argc, vm->thread_fuel, &result,
                                  &fuel_used);
  vm->thread_result = result;
  vm->thread_fuel_used = fuel_used;
  return 0;
}
static int vm_thread_create(AirVmThread *t, int (*fn)(void *), void *arg) {
  return thrd_create(t, fn, arg);
}
static int vm_thread_join(AirVmThread t) { int rc = 0; return thrd_join(t, &rc); }
#endif
#endif

AirInterpretStatus air_vm_spawn(AirBcVm *parent, unsigned entry,
                                const uint64_t *args, size_t argc,
                                uint64_t fuel, AirBcVm **thread_out) {
  if (!parent || !thread_out || entry >= parent->nfuncs ||
      (argc && !args) || !parent->func_table[entry].fn)
    return AIR_INTERPRET_INVALID;
  *thread_out = NULL;
#if !AIR_VM_HAVE_THREADS
  return AIR_INTERPRET_UNSUPPORTED;
#else
  AirVmConfig cfg = {
    .max_depth = parent->max_depth,
    .hot_threshold = parent->hot_threshold,
    .mode = parent->mode,
    .jit_compile = parent->jit_compile,
    .jit_free = parent->jit_free,
    .jit_ctx = parent->jit_ctx,
  };
  AirInterpretStatus err = AIR_INTERPRET_INVALID;
  AirBcVm *child = air_vm_create_thread(parent->shared, &cfg, &err);
  if (!child) return err;
  if (argc) {
    child->thread_args = malloc(argc * sizeof *child->thread_args);
    if (!child->thread_args) {
      air_vm_free(child);
      return AIR_INTERPRET_NO_MEMORY;
    }
    memcpy(child->thread_args, args, argc * sizeof *child->thread_args);
  }
  child->thread_argc = argc;
  child->thread_entry = entry;
  child->thread_fuel = fuel;
  AirVmThread *handle = malloc(sizeof *handle);
  if (!handle || vm_thread_create(handle, vm_thread_main, child) != 0) {
    free(handle);
    air_vm_free(child);
    return AIR_INTERPRET_NO_MEMORY;
  }
  child->os_thread = handle;
  child->thread_started = 1;
  *thread_out = child;
  return AIR_INTERPRET_OK;
#endif
}

AirInterpretStatus air_vm_join(AirBcVm *thread, uint64_t *result,
                               uint64_t *fuel_used) {
  if (!thread || !thread->thread_started || !thread->os_thread)
    return AIR_INTERPRET_INVALID;
#if AIR_VM_HAVE_THREADS
  AirVmThread *handle = thread->os_thread;
  if (vm_thread_join(*handle) != 0) return AIR_INTERPRET_INVALID;
  free(handle);
  thread->os_thread = NULL;
  thread->thread_started = 0;
  if (result) *result = thread->thread_result;
  if (fuel_used) *fuel_used = thread->thread_fuel_used;
  AirInterpretStatus st = thread->thread_status;
  if (st != AIR_INTERPRET_OK)
    fprintf(stderr, "air_vm_join diagnostic: %s: %s\n",
            air_interpret_status_name(st), thread->diagnostic);
  air_vm_free(thread);
  return st;
#else
  (void)result;
  return AIR_INTERPRET_UNSUPPORTED;
#endif
}


static AirInterpretStatus func_table_reserve(AirBcVm *vm) {
  AirVmShared *sh = vm->shared;
  if (sh->nfuncs < sh->func_cap) return AIR_INTERPRET_OK;
  size_t next_cap = sh->func_cap ? sh->func_cap * 2u : 16u;
  AirVmFuncEntry *next = realloc(sh->func_table, next_cap * sizeof *next);
  if (!next) return AIR_INTERPRET_NO_MEMORY;
  sh->func_table = next;
  sh->func_cap = next_cap;
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_add_function(AirBcVm *vm,
                                       const AirFunction *fn,
                                       const char *name,
                                       const AirType *arg_types,
                                       AirType ret_type,
                                       unsigned *idx_out) {
  if (!vm || !fn || !fn->nb) return AIR_INTERPRET_INVALID;
  AirInterpretStatus st = func_table_reserve(vm);
  if (st != AIR_INTERPRET_OK) return st;
  AirVmShared *sh = vm->shared;
  AirVmFuncEntry *e = &sh->func_table[sh->nfuncs];
  memset(e, 0, sizeof *e);
  e->fn = fn;
  e->ret_type = ret_type;
  e->hot_threshold = vm->hot_threshold;
  e->is_vararg = fn->is_vararg;
  e->import_idx = AIR_VM_IMPORT_NONE;
  e->argc = fn->argc;
  /* Cache the widest block value span once; vm_frame_init needs it on every
   * call and the function IR is immutable for the VM's lifetime. */
  for (unsigned k = 0; k < fn->nb; ++k) {
    unsigned span = fn->block[k].end - fn->block[k].start;
    if (span > e->max_local) e->max_local = span;
  }
  /* Precompute the per-value arity once: the dispatch loop otherwise runs the
   * air_mode_arity() switch for every executed AIR value. */
  if (fn->nv) {
    e->arity = malloc(fn->nv * sizeof *e->arity);
    if (!e->arity) return AIR_INTERPRET_NO_MEMORY;
    for (unsigned k = 0; k < fn->nv; ++k) {
      AirOp op = fn->v[k].op;
      /* These are pre-native semantic C operations, not a bytecode
       * cursor ABI. Refuse before publishing/executing the function. */
      if (op == AIR_C_REG_GUARD || air_is_f80_semantic(op) || air_is_i128_semantic(op) || op == AIR_VA_ARG || op == AIR_VA_COPY || op == AIR_VA_END) {
        free(e->arity); e->arity = NULL;
        return AIR_INTERPRET_UNSUPPORTED;
      }
      e->arity[k] = (int8_t)air_mode_arity(op, fn->v[k].aux);
    }
  }
  for (unsigned k = 0; k < fn->nv; ++k)
    if (fn->v[k].op == AIR_SYSV_VA_START) { e->uses_va_start = 1; break; }
  /* Frame geometry and the SysV fixed-argument classification depend only on
   * the function, not on the activation; vm_frame_init ran both per call. */
  {
    unsigned gi = 0, xi = 0, st = 0;
    for (unsigned i = 0; i < fn->argc; ++i)
      vm_classify_fixed_arg(fn, i, &gi, &xi, &st);
    e->va_gp = gi; e->va_sse = xi; e->va_stack = st;
    size_t frame_bytes = align_up((size_t)fn->frame_size + (size_t)fn->extra_frame, 16u);
    size_t va_bytes = e->uses_va_start ? 176u : 0u;
    size_t pin_bytes = fn->npins ? align_up((size_t)fn->npins * 8u, 8u) : 0u;
    e->pin_bytes = (unsigned)pin_bytes;
    e->frame_total = (unsigned)align_up(frame_bytes + va_bytes + pin_bytes, 16u);
  }
  if (name) {
    e->name = dup_cstr(name);
    if (!e->name) { free(e->arity); e->arity = NULL; return AIR_INTERPRET_NO_MEMORY; }
  }
  if (fn->argc && arg_types) {
    e->arg_types = calloc(fn->argc, sizeof *e->arg_types);
    if (!e->arg_types) {
      free((void *)e->name);
      e->name = NULL;
      free(e->arity);
      e->arity = NULL;
      return AIR_INTERPRET_NO_MEMORY;
    }
    memcpy(e->arg_types, arg_types, fn->argc * sizeof *e->arg_types);
  }
  if (idx_out) *idx_out = (unsigned)sh->nfuncs;
  ++sh->nfuncs;
  vm_refresh_shared(vm);
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_load_bundle(AirBcVm *vm, const AirScalarBundle *bundle) {
  if (!vm || !bundle) return AIR_INTERPRET_INVALID;
  size_t count = air_scalar_bundle_func_count(bundle);
  for (size_t i = 0; i < count; ++i) {
    AirScalarBundleFn desc;
    if (!air_scalar_bundle_get_func(bundle, i, &desc))
      return AIR_INTERPRET_INVALID;
    AirInterpretStatus st = air_vm_add_function(vm, desc.function, NULL,
                                                desc.arg_types, desc.ret_type, NULL);
    if (st != AIR_INTERPRET_OK) return st;
  }
  return AIR_INTERPRET_OK;
}

int air_vm_find_function(const AirBcVm *vm, const char *name) {
  if (!vm || !name) return -1;
  for (size_t i = 0; i < vm->nfuncs; ++i) {
    if (vm->func_table[i].name && !strcmp(vm->func_table[i].name, name))
      return (int)i;
  }
  return -1;
}

AirInterpretStatus air_vm_register_import(AirBcVm *vm,
                                          const char *name,
                                          AirVmHostFn fn,
                                          void *user_ctx,
                                          unsigned *idx_out) {
  if (!vm || !name || !fn) return AIR_INTERPRET_INVALID;
  vm_heap_lock(vm);
  AirInterpretStatus st = shared_register_import(vm->shared, name, fn, user_ctx, idx_out);
  vm_heap_unlock(vm);
  vm_refresh_shared(vm);
  return st;
}

int air_vm_find_import(const AirBcVm *vm, const char *name) {
  if (!vm || !name) return -1;
  for (size_t i = 0; i < vm->nimports; ++i) {
    if (vm->imports[i].name && !strcmp(vm->imports[i].name, name))
      return (int)i;
  }
  return -1;
}

AirInterpretStatus air_vm_call_import(AirBcVm *vm,
                                      unsigned import_idx,
                                      const uint64_t *args,
                                      size_t argc,
                                      uint64_t *result) {
  if (!vm || import_idx >= vm->nimports || !result) return AIR_INTERPRET_INVALID;
  const AirVmHostImport *imp = &vm->imports[import_idx];
  return imp->fn(vm, imp->user_ctx, args, argc, result);
}

/* ---- General-program extensions: imports, data, code addresses ---------- */

AirInterpretStatus air_vm_bind_import_idx(AirBcVm *vm,
                                          unsigned func_idx,
                                          unsigned import_idx) {
  if (!vm || func_idx >= vm->nfuncs || import_idx >= vm->nimports)
    return AIR_INTERPRET_INVALID;
  vm->func_table[func_idx].import_idx = (int)import_idx;
  if (vm->func_table[func_idx].fn)
    vm->func_table[func_idx].argc = vm->func_table[func_idx].fn->argc;
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_bind_import(AirBcVm *vm,
                                      unsigned func_idx,
                                      const char *import_name) {
  if (!vm || func_idx >= vm->nfuncs || !import_name) return AIR_INTERPRET_INVALID;
  int import_idx = air_vm_find_import(vm, import_name);
  if (import_idx < 0) return AIR_INTERPRET_INVALID;
  return air_vm_bind_import_idx(vm, func_idx, (unsigned)import_idx);
}

int air_vm_function_import(const AirBcVm *vm, unsigned func_idx) {
  if (!vm || func_idx >= vm->nfuncs) return AIR_VM_IMPORT_NONE;
  return vm->func_table[func_idx].import_idx;
}

AirInterpretStatus air_vm_add_import_function(AirBcVm *vm,
                                              const char *name,
                                              const char *import_name,
                                              unsigned argc,
                                              int is_vararg,
                                              AirType ret_type,
                                              unsigned *idx_out) {
  if (!vm || !import_name || (unsigned)ret_type >= AIR_TYPE_COUNT)
    return AIR_INTERPRET_INVALID;
  int import_idx = air_vm_find_import(vm, import_name);
  if (import_idx < 0) return AIR_INTERPRET_INVALID;
  AirInterpretStatus st = func_table_reserve(vm);
  if (st != AIR_INTERPRET_OK) return st;
  AirVmShared *sh = vm->shared;
  AirVmFuncEntry *e = &sh->func_table[sh->nfuncs];
  memset(e, 0, sizeof *e);
  e->ret_type = ret_type;
  e->hot_threshold = vm->hot_threshold;
  e->is_vararg = is_vararg ? 1u : 0u;
  e->import_idx = import_idx;
  e->argc = argc;
  if (name) {
    e->name = dup_cstr(name);
    if (!e->name) return AIR_INTERPRET_NO_MEMORY;
  }
  if (idx_out) *idx_out = (unsigned)sh->nfuncs;
  ++sh->nfuncs;
  vm_refresh_shared(vm);
  return AIR_INTERPRET_OK;
}

int air_vm_data_base(const AirBcVm *vm, unsigned data_idx, uint64_t *base_out) {
  const AirVmShared *sh = vm ? vm->shared : NULL;
  if (!sh || data_idx >= sh->ndata || !sh->data_bases[data_idx]) return 0;
  if (base_out) *base_out = sh->data_bases[data_idx];
  return 1;
}

AirInterpretStatus air_vm_map_data(AirBcVm *vm, unsigned data_idx, uint64_t guest_addr) {
  if (!vm) return AIR_INTERPRET_INVALID;
  if (guest_addr && !range_ok(vm->mem_size, guest_addr, 1u))
    return AIR_INTERPRET_MEMORY_BOUNDS;
  AirVmShared *sh = vm->shared;
  vm_heap_lock(vm);
  if (data_idx >= sh->data_cap) {
    size_t next_cap = sh->data_cap ? sh->data_cap : 8u;
    while (next_cap <= data_idx) {
      if (next_cap > SIZE_MAX / 2u) { vm_heap_unlock(vm); return AIR_INTERPRET_NO_MEMORY; }
      next_cap *= 2u;
    }
    if (next_cap > SIZE_MAX / sizeof *sh->data_bases) {
      vm_heap_unlock(vm); return AIR_INTERPRET_NO_MEMORY;
    }
    uint64_t *next = realloc(sh->data_bases, next_cap * sizeof *next);
    if (!next) { vm_heap_unlock(vm); return AIR_INTERPRET_NO_MEMORY; }
    memset(next + sh->data_cap, 0, (next_cap - sh->data_cap) * sizeof *next);
    sh->data_bases = next;
    sh->data_cap = next_cap;
  }
  sh->data_bases[data_idx] = guest_addr;
  if (sh->ndata <= data_idx) sh->ndata = (size_t)data_idx + 1u;
  vm_heap_unlock(vm);
  vm_refresh_shared(vm);
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_add_data(AirBcVm *vm,
                                   const void *bytes,
                                   size_t len,
                                   size_t align,
                                   unsigned *data_idx_out,
                                   uint64_t *addr_out) {
  if (!vm || (len && !bytes)) return AIR_INTERPRET_INVALID;
  uint64_t addr = 0;
  AirInterpretStatus st = air_vm_alloc(vm, len ? len : 1u, align, &addr);
  if (st != AIR_INTERPRET_OK) return st;
  if (len) {
    st = air_vm_write(vm, addr, bytes, len);
    if (st != AIR_INTERPRET_OK) return st;
  }
  unsigned data_idx = (unsigned)vm->ndata;
  st = air_vm_map_data(vm, data_idx, addr);
  if (st != AIR_INTERPRET_OK) return st;
  if (data_idx_out) *data_idx_out = data_idx;
  if (addr_out) *addr_out = addr;
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_set_code_base(AirBcVm *vm, uint64_t base) {
  if (!vm) return AIR_INTERPRET_INVALID;
  if (base && (base % AIR_VM_CODE_STRIDE) != 0u) return AIR_INTERPRET_INVALID;
  vm->shared->code_base = base;
  vm_refresh_shared(vm);
  return AIR_INTERPRET_OK;
}

uint64_t air_vm_function_code_addr(const AirBcVm *vm, unsigned func_idx) {
  if (!vm || !vm->shared->code_base || func_idx >= vm->shared->nfuncs) return 0;
  uint64_t span = (uint64_t)func_idx * (uint64_t)AIR_VM_CODE_STRIDE;
  if (vm->shared->code_base > UINT64_MAX - span) return 0;
  return vm->shared->code_base + span;
}

AirInterpretStatus air_vm_set_segment_base(AirBcVm *vm, int is_gs, uint64_t base) {
  if (!vm) return AIR_INTERPRET_INVALID;
  if (base && !range_ok(vm->mem_size, base, 1u)) return AIR_INTERPRET_MEMORY_BOUNDS;
  if (is_gs) vm->seg_base_gs = base;
  else vm->seg_base_fs = base;
  return AIR_INTERPRET_OK;
}

int air_vm_tls_offset(const AirBcVm *vm, unsigned tls_idx, uint64_t *offset_out) {
  const AirVmShared *sh = vm ? vm->shared : NULL;
  if (!sh || tls_idx >= sh->ntls) return 0;
  if (offset_out) *offset_out = sh->tls_offsets[tls_idx];
  return 1;
}

int air_vm_tls_addr(const AirBcVm *vm, unsigned tls_idx, uint64_t *addr_out) {
  if (!vm || !vm->seg_base_fs) return 0;
  uint64_t offset = 0;
  if (!air_vm_tls_offset(vm, tls_idx, &offset)) return 0;
  if (addr_out) *addr_out = vm->seg_base_fs + offset;
  return 1;
}

AirInterpretStatus air_vm_map_tls(AirBcVm *vm, unsigned tls_idx, uint64_t offset) {
  if (!vm) return AIR_INTERPRET_INVALID;
  AirVmShared *sh = vm->shared;
  vm_heap_lock(vm);
  if (tls_idx >= sh->tls_cap) {
    size_t next_cap = sh->tls_cap ? sh->tls_cap : 8u;
    while (next_cap <= tls_idx) {
      if (next_cap > SIZE_MAX / 2u) { vm_heap_unlock(vm); return AIR_INTERPRET_NO_MEMORY; }
      next_cap *= 2u;
    }
    if (next_cap > SIZE_MAX / sizeof *sh->tls_offsets) {
      vm_heap_unlock(vm); return AIR_INTERPRET_NO_MEMORY;
    }
    uint64_t *next = realloc(sh->tls_offsets, next_cap * sizeof *next);
    if (!next) { vm_heap_unlock(vm); return AIR_INTERPRET_NO_MEMORY; }
    sh->tls_offsets = next;
    sh->tls_cap = next_cap;
  }
  /* Indices between the high-water mark and this one were never mapped: they
   * must read as zero instead of stale table contents. */
  if (sh->ntls <= tls_idx) {
    memset(&sh->tls_offsets[sh->ntls], 0,
           ((size_t)tls_idx + 1u - sh->ntls) * sizeof *sh->tls_offsets);
    sh->ntls = (size_t)tls_idx + 1u;
  }
  sh->tls_offsets[tls_idx] = offset;
  vm_heap_unlock(vm);
  return AIR_INTERPRET_OK;
}

/* Translate an indirect AIR_CALL operand: a synthetic code address when the
 * code window is enabled, otherwise the historical raw function index. */
static AirInterpretStatus vm_resolve_callee(const AirBcVm *vm,
                                            uint64_t target,
                                            unsigned *callee_idx) {
  if (!vm || !callee_idx) return AIR_INTERPRET_INVALID;
  if (vm->shared->code_base && target >= vm->shared->code_base) {
    uint64_t off = target - vm->shared->code_base;
    if ((off % AIR_VM_CODE_STRIDE) != 0u) return AIR_INTERPRET_INVALID;
    uint64_t idx = off / AIR_VM_CODE_STRIDE;
    if (idx >= vm->nfuncs) return AIR_INTERPRET_INVALID;
    *callee_idx = (unsigned)idx;
    return AIR_INTERPRET_OK;
  }
  if (target >= vm->nfuncs) return AIR_INTERPRET_INVALID;
  *callee_idx = (unsigned)target;
  return AIR_INTERPRET_OK;
}

/* ---- Guest heap -------------------------------------------------------
 * Every block is [GuestAllocHdr][payload][u64 payload size]. The trailing
 * size makes backward coalescing O(1). Free blocks keep an intrusive doubly
 * linked list (prev/next guest offsets) in their first 16 payload bytes, with
 * vm->shared->free_head as the head, so allocating from or merging a free block never
 * rescans the heap the way the old first-fit-from-base walk did. */
enum { AIR_VM_FREE_PROBES = 64, AIR_VM_MIN_PAYLOAD = 16 };

static void heap_hdr_load(const AirBcVm *vm, size_t off, GuestAllocHdr *h) {
  memcpy(h, vm->mem_base + off, sizeof *h);
}
/* The block headers, footers and free-list links all live in guest-writable
 * linear memory, so every field read back must be re-bounded before it is
 * used as an offset. want_free=0 checks an in-use block (free), 1 a free one. */
static int heap_block_ok(const AirBcVm *vm, size_t off, int want_free,
                         GuestAllocHdr *out) {
  size_t hdr = sizeof(GuestAllocHdr);
  size_t top = vm->shared->heap_top;
  if (off < vm->heap_base || off > top || hdr > top - off) return 0;
  GuestAllocHdr h;
  heap_hdr_load(vm, off, &h);
  if (h.magic != AIR_VM_ALLOC_MAGIC || h.in_use != (want_free ? 0u : 1u) ||
      h.size < AIR_VM_MIN_PAYLOAD || h.size > top - off - hdr)
    return 0;
  if (out) *out = h;
  return 1;
}
static void heap_hdr_store(AirBcVm *vm, size_t off, const GuestAllocHdr *h) {
  memcpy(vm->mem_base + off, h, sizeof *h);
}
static void heap_footer_store(AirBcVm *vm, size_t pay, size_t size) {
  uint64_t v = size;
  memcpy(vm->mem_base + pay + size, &v, sizeof v);
}
static size_t heap_footer_load(const AirBcVm *vm, size_t at) {
  uint64_t v;
  memcpy(&v, vm->mem_base + at, sizeof v);
  return (size_t)v;
}
static void free_links_store(AirBcVm *vm, size_t off, size_t prev, size_t next) {
  memcpy(vm->mem_base + off + sizeof(GuestAllocHdr), &prev, sizeof prev);
  memcpy(vm->mem_base + off + sizeof(GuestAllocHdr) + sizeof prev, &next, sizeof next);
}
static void free_links_load(const AirBcVm *vm, size_t off, size_t *prev, size_t *next) {
  memcpy(prev, vm->mem_base + off + sizeof(GuestAllocHdr), sizeof *prev);
  memcpy(next, vm->mem_base + off + sizeof(GuestAllocHdr) + sizeof *prev, sizeof *next);
}
static void free_list_insert(AirBcVm *vm, size_t off) {
  size_t head = vm->shared->free_head;
  free_links_store(vm, off, SIZE_MAX, head);
  if (head != SIZE_MAX) {
    size_t prev, next;
    free_links_load(vm, head, &prev, &next);
    free_links_store(vm, head, off, next);
  }
  vm->shared->free_head = off;
}
static int free_list_remove(AirBcVm *vm, size_t off) {
  size_t prev = SIZE_MAX, next = SIZE_MAX;
  if (!heap_block_ok(vm, off, 1, NULL)) return 0;
  free_links_load(vm, off, &prev, &next);
  /* The links are guest-writable: never dereference an unvalidated node. */
  if ((prev != SIZE_MAX && !heap_block_ok(vm, prev, 1, NULL)) ||
      (next != SIZE_MAX && !heap_block_ok(vm, next, 1, NULL)))
    return 0;
  if (prev == SIZE_MAX) {
    vm->shared->free_head = next;
  } else {
    size_t pp, nn;
    free_links_load(vm, prev, &pp, &nn);
    free_links_store(vm, prev, pp, next);
  }
  if (next != SIZE_MAX) {
    size_t pp, nn;
    free_links_load(vm, next, &pp, &nn);
    free_links_store(vm, next, prev, nn);
  }
  return 1;
}

/* Carve `payload` bytes out of a free block, splitting the tail when it can
 * still hold the minimum free block. The caller already bounded the block. */
static int heap_take_free(AirBcVm *vm, size_t off, size_t payload,
                          uint64_t *guest_addr_out) {
  GuestAllocHdr h;
  if (!heap_block_ok(vm, off, 1, &h) || !free_list_remove(vm, off)) return 0;
  size_t pay = off + sizeof(GuestAllocHdr);
  size_t tail_min = sizeof(GuestAllocHdr) + sizeof(uint64_t) + AIR_VM_MIN_PAYLOAD;
  if (h.size >= payload + tail_min) {
    size_t new_off = pay + payload + sizeof(uint64_t);
    size_t new_size = h.size - payload - sizeof(uint64_t) - sizeof(GuestAllocHdr);
    h.size = payload;
    h.in_use = 1;
    heap_hdr_store(vm, off, &h);
    heap_footer_store(vm, pay, payload);
    GuestAllocHdr nh = {.magic = AIR_VM_ALLOC_MAGIC, .in_use = 0, .size = new_size};
    heap_hdr_store(vm, new_off, &nh);
    heap_footer_store(vm, new_off + sizeof(GuestAllocHdr), new_size);
    free_list_insert(vm, new_off);
    memset(vm->mem_base + pay, 0, payload);
  } else {
    h.in_use = 1;
    heap_hdr_store(vm, off, &h);
    heap_footer_store(vm, pay, (size_t)h.size);
    memset(vm->mem_base + pay, 0, (size_t)h.size);
  }
  *guest_addr_out = (uint64_t)pay;
  return 1;
}


/* First-fit free-list walk with adjacent-block coalescing, falling back to
 * bump allocation from heap_top toward heap_limit. */
static AirInterpretStatus vm_alloc_locked(AirBcVm *vm,
                                          size_t size,
                                          size_t align,
                                          uint64_t *guest_addr_out) {
  if (!vm || !guest_addr_out) return AIR_INTERPRET_INVALID;
  if (!size) size = 8u;
  if (align < 8u) align = 8u;
  size_t payload = align_up(size, 8u);
  if (payload < size) return AIR_INTERPRET_NO_MEMORY; /* rounding wrapped */
  if (payload < AIR_VM_MIN_PAYLOAD) payload = AIR_VM_MIN_PAYLOAD; /* holds free links */
  size_t hdr_size = sizeof(GuestAllocHdr);
  if (payload > SIZE_MAX - hdr_size - sizeof(uint64_t))
    return AIR_INTERPRET_NO_MEMORY;
  size_t total = hdr_size + payload + sizeof(uint64_t);

  /* Bounded first-fit over free blocks. */
  size_t cursor = vm->shared->free_head;
  for (unsigned probes = 0; cursor != SIZE_MAX && probes < AIR_VM_FREE_PROBES; ++probes) {
    GuestAllocHdr h;
    size_t prev, next;
    if (!heap_block_ok(vm, cursor, 1, &h)) return AIR_INTERPRET_INVALID;
    size_t pay = cursor + hdr_size;
    if (h.size >= payload && pay % align == 0u) {
      if (!heap_take_free(vm, cursor, payload, guest_addr_out))
        return AIR_INTERPRET_INVALID;
      return AIR_INTERPRET_OK;
    }
    free_links_load(vm, cursor, &prev, &next);
    cursor = next;
  }

  /* Bump-allocate with header alignment so payload meets `align`. */
  size_t hdr_off = vm->shared->heap_top;
  size_t pay = align_up(hdr_off + hdr_size, align);
  if (pay >= hdr_off) {
    hdr_off = pay - hdr_size;
    if (pay <= vm->shared->heap_ceiling && total <= vm->shared->heap_ceiling - pay) {
      GuestAllocHdr h = {.magic = AIR_VM_ALLOC_MAGIC, .in_use = 1, .size = payload};
      heap_hdr_store(vm, hdr_off, &h);
      heap_footer_store(vm, pay, payload);
      memset(vm->mem_base + pay, 0, payload);
      vm->shared->heap_top = pay + payload + sizeof(uint64_t);
      *guest_addr_out = (uint64_t)pay;
      return AIR_INTERPRET_OK;
    }
  }

  /* Bump space is gone: one full pass over the free list may still satisfy a
   * fragmented request before we report exhaustion. The links live in
   * guest-writable memory, so a forged cycle must not spin here forever: a
   * sound list cannot hold more nodes than the heap holds minimum-size
   * blocks (header + footer + minimum payload). */
  size_t max_nodes = vm->shared->heap_ceiling /
                     (sizeof(GuestAllocHdr) + sizeof(uint64_t) + AIR_VM_MIN_PAYLOAD) + 1u;
  size_t visited = 0;
  cursor = vm->shared->free_head;
  while (cursor != SIZE_MAX && visited++ < max_nodes) {
    GuestAllocHdr h;
    size_t prev, next;
    if (!heap_block_ok(vm, cursor, 1, &h)) return AIR_INTERPRET_INVALID;
    size_t pay = cursor + hdr_size;
    if (h.size >= payload && pay % align == 0u) {
      if (!heap_take_free(vm, cursor, payload, guest_addr_out))
        return AIR_INTERPRET_INVALID;
      return AIR_INTERPRET_OK;
    }
    free_links_load(vm, cursor, &prev, &next);
    cursor = next;
  }
  /* Still on a node after the maximum possible block count: cyclic or
   * otherwise corrupt guest-written links. */
  if (cursor != SIZE_MAX) return AIR_INTERPRET_INVALID;
  return AIR_INTERPRET_NO_MEMORY;
}

static AirInterpretStatus vm_free_locked(AirBcVm *vm, uint64_t guest_addr) {
  if (!vm) return AIR_INTERPRET_INVALID;
  if (!guest_addr) return AIR_INTERPRET_OK; /* free(NULL) is a no-op */
  size_t hdr_size = sizeof(GuestAllocHdr);
  if (guest_addr < vm->heap_base + hdr_size || guest_addr >= vm->shared->heap_top)
    return AIR_INTERPRET_MEMORY_BOUNDS;
  size_t off = (size_t)guest_addr - hdr_size;
  GuestAllocHdr h;
  /* The header is in guest-writable memory: re-bound its size before use. */
  if (!heap_block_ok(vm, off, 0, &h)) return AIR_INTERPRET_INVALID;
  h.in_use = 0;

  /* Coalesce with the following free block: unlink is O(1). */
  size_t next_off = (size_t)guest_addr + (size_t)h.size + sizeof(uint64_t);
  if (next_off + hdr_size <= vm->shared->heap_top) {
    GuestAllocHdr next;
    heap_hdr_load(vm, next_off, &next);
    if (next.magic == AIR_VM_ALLOC_MAGIC && !next.in_use) {
      if (!heap_block_ok(vm, next_off, 1, &next) || !free_list_remove(vm, next_off))
        return AIR_INTERPRET_INVALID;
      h.size += hdr_size + sizeof(uint64_t) + next.size;
    }
  }
  /* Coalesce backward using the previous block's trailing size. Both the
   * footer and the merged size are derived from bounded values, never from
   * the possibly stale previous header size. */
  if (off > vm->heap_base && off - vm->heap_base >= hdr_size + sizeof(uint64_t)) {
    size_t psize = heap_footer_load(vm, off - sizeof(uint64_t));
    if (psize <= off - vm->heap_base - hdr_size - sizeof(uint64_t)) {
      size_t prev_off = off - sizeof(uint64_t) - psize - hdr_size;
      GuestAllocHdr prev;
      if (heap_block_ok(vm, prev_off, 1, &prev)) {
        if (!free_list_remove(vm, prev_off)) return AIR_INTERPRET_INVALID;
        h.size = psize + hdr_size + sizeof(uint64_t) + h.size;
        off = prev_off;
      }
    }
  }
  heap_hdr_store(vm, off, &h);
  heap_footer_store(vm, off + hdr_size, (size_t)h.size);
  free_list_insert(vm, off);
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_alloc(AirBcVm *vm, size_t size, size_t align,
                                uint64_t *guest_addr_out) {
  if (!vm) return AIR_INTERPRET_INVALID;
  vm_heap_lock(vm);
  AirInterpretStatus st = vm_alloc_locked(vm, size, align, guest_addr_out);
  vm_heap_unlock(vm);
  return st;
}

AirInterpretStatus air_vm_free_mem(AirBcVm *vm, uint64_t guest_addr) {
  if (!vm) return AIR_INTERPRET_INVALID;
  vm_heap_lock(vm);
  AirInterpretStatus st = vm_free_locked(vm, guest_addr);
  vm_heap_unlock(vm);
  return st;
}

/* ---- Guest-memory atomic helpers ------------------------------------
 * Single-threaded VMs keep the original plain memcpy path. Multi-threaded
 * VMs use C11 sequentially-consistent atomics for naturally aligned words
 * and a striped lock for unaligned accesses (documented limitation). */

static AirVmLock *vm_stripe(AirBcVm *vm, uint64_t addr) {
  AirVmLock *locks = (AirVmLock *)vm->shared->atomic_locks;
  return &locks[(addr >> 3) & (AIR_VM_ATOMIC_STRIPES - 1u)];
}

static uint64_t vm_mem_load(const AirBcVm *vm, size_t addr, unsigned width) {
  const uint8_t *p = vm->mem_base + addr;
  /* Naturally aligned guest words always use real atomics: the thread count
   * is dynamic, so "currently single-threaded" is not a stable property and
   * must never downgrade an atomic to a plain access. */
  if ((addr % width) != 0) return read_le(p, width);
#if defined(__GNUC__) || defined(__clang__)
  switch (width) {
  case 1: return __atomic_load_n((const uint8_t *)p, __ATOMIC_RELAXED);
  case 2: return __atomic_load_n((const uint16_t *)p, __ATOMIC_RELAXED);
  case 4: return __atomic_load_n((const uint32_t *)p, __ATOMIC_RELAXED);
  default: return __atomic_load_n((const uint64_t *)p, __ATOMIC_RELAXED);
  }
#else
  return read_le(p, width);
#endif
}

static void vm_mem_store(const AirBcVm *vm, size_t addr, unsigned width, uint64_t val) {
  uint8_t *p = vm->mem_base + addr;
  if ((addr % width) != 0) { write_le(p, width, val); return; }
#if defined(__GNUC__) || defined(__clang__)
  switch (width) {
  case 1: __atomic_store_n((uint8_t *)p, (uint8_t)val, __ATOMIC_RELAXED); break;
  case 2: __atomic_store_n((uint16_t *)p, (uint16_t)val, __ATOMIC_RELAXED); break;
  case 4: __atomic_store_n((uint32_t *)p, (uint32_t)val, __ATOMIC_RELAXED); break;
  default: __atomic_store_n((uint64_t *)p, val, __ATOMIC_RELAXED); break;
  }
#else
  write_le(p, width, val);
#endif
}

#if defined(__GNUC__) || defined(__clang__)
#define VM_RMW_SWITCH(T) do { \
    T oldv; \
    switch (op) { \
    case AIR_RMW_ADD: oldv = __atomic_fetch_add((T *)p, (T)operand, __ATOMIC_SEQ_CST); break; \
    case AIR_RMW_SUB: oldv = __atomic_fetch_sub((T *)p, (T)operand, __ATOMIC_SEQ_CST); break; \
    case AIR_RMW_AND: oldv = __atomic_fetch_and((T *)p, (T)operand, __ATOMIC_SEQ_CST); break; \
    case AIR_RMW_OR:  oldv = __atomic_fetch_or((T *)p, (T)operand, __ATOMIC_SEQ_CST); break; \
    default:          oldv = __atomic_fetch_xor((T *)p, (T)operand, __ATOMIC_SEQ_CST); break; \
    } \
    *old_out = (uint64_t)oldv; \
  } while (0)
#endif

static AirInterpretStatus vm_atomic_rmw(AirBcVm *vm, uint64_t addr, unsigned width,
                                        unsigned op, uint64_t operand,
                                        uint64_t *old_out) {
  if (!old_out || (width != 1 && width != 2 && width != 4 && width != 8))
    return AIR_INTERPRET_INVALID;
  if (!range_ok(vm->mem_size, addr, width)) return AIR_INTERPRET_MEMORY_BOUNDS;
  uint8_t *p = vm->mem_base + (size_t)addr;
#if defined(__GNUC__) || defined(__clang__)
  if ((addr % width) == 0) {
    atomic_thread_fence(memory_order_seq_cst);
    switch (width) {
    case 1: VM_RMW_SWITCH(uint8_t); break;
    case 2: VM_RMW_SWITCH(uint16_t); break;
    case 4: VM_RMW_SWITCH(uint32_t); break;
    default: VM_RMW_SWITCH(uint64_t); break;
    }
    atomic_thread_fence(memory_order_seq_cst);
    return AIR_INTERPRET_OK;
  }
#endif
  AirVmLock *stripe = vm_stripe(vm, addr);
  vm_lock(stripe);
  uint64_t old = read_le(p, width), next = old;
  switch (op) {
  case AIR_RMW_ADD: next = old + operand; break;
  case AIR_RMW_SUB: next = old - operand; break;
  case AIR_RMW_AND: next = old & operand; break;
  case AIR_RMW_OR:  next = old | operand; break;
  default:          next = old ^ operand; break;
  }
  write_le(p, width, mask_width(next, width));
  vm_unlock(stripe);
  *old_out = old;
  return AIR_INTERPRET_OK;
}

static AirInterpretStatus vm_atomic_cas(AirBcVm *vm, uint64_t addr, unsigned width,
                                        uint64_t expected, uint64_t replacement,
                                        uint64_t *old_out) {
  if (!old_out || (width != 1 && width != 2 && width != 4 && width != 8))
    return AIR_INTERPRET_INVALID;
  if (!range_ok(vm->mem_size, addr, width)) return AIR_INTERPRET_MEMORY_BOUNDS;
  uint8_t *p = vm->mem_base + (size_t)addr;
#if defined(__GNUC__) || defined(__clang__)
  if ((addr % width) == 0) {
    atomic_thread_fence(memory_order_seq_cst);
    switch (width) {
    case 1: { uint8_t e = (uint8_t)expected; __atomic_compare_exchange_n((uint8_t *)p, &e, (uint8_t)replacement, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); *old_out = e; break; }
    case 2: { uint16_t e = (uint16_t)expected; __atomic_compare_exchange_n((uint16_t *)p, &e, (uint16_t)replacement, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); *old_out = e; break; }
    case 4: { uint32_t e = (uint32_t)expected; __atomic_compare_exchange_n((uint32_t *)p, &e, (uint32_t)replacement, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); *old_out = e; break; }
    default: { uint64_t e = expected; __atomic_compare_exchange_n((uint64_t *)p, &e, replacement, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); *old_out = e; break; }
    }
    atomic_thread_fence(memory_order_seq_cst);
    return AIR_INTERPRET_OK;
  }
#endif
  AirVmLock *stripe = vm_stripe(vm, addr);
  vm_lock(stripe);
  uint64_t cur = read_le(p, width);
  if (cur == mask_width(expected, width)) write_le(p, width, mask_width(replacement, width));
  vm_unlock(stripe);
  *old_out = cur;
  return AIR_INTERPRET_OK;
}

static AirInterpretStatus vm_atomic_exchange(AirBcVm *vm, uint64_t addr, unsigned width,
                                             uint64_t value, uint64_t *old_out) {
  if (!old_out || (width != 1 && width != 2 && width != 4 && width != 8))
    return AIR_INTERPRET_INVALID;
  if (!range_ok(vm->mem_size, addr, width)) return AIR_INTERPRET_MEMORY_BOUNDS;
  uint8_t *p = vm->mem_base + (size_t)addr;
#if defined(__GNUC__) || defined(__clang__)
  if ((addr % width) == 0) {
    switch (width) {
    case 1: *old_out = __atomic_exchange_n((uint8_t *)p, (uint8_t)value, __ATOMIC_SEQ_CST); break;
    case 2: *old_out = __atomic_exchange_n((uint16_t *)p, (uint16_t)value, __ATOMIC_SEQ_CST); break;
    case 4: *old_out = __atomic_exchange_n((uint32_t *)p, (uint32_t)value, __ATOMIC_SEQ_CST); break;
    default: *old_out = __atomic_exchange_n((uint64_t *)p, value, __ATOMIC_SEQ_CST); break;
    }
    return AIR_INTERPRET_OK;
  }
#endif
  AirVmLock *stripe = vm_stripe(vm, addr);
  vm_lock(stripe);
  *old_out = read_le(p, width);
  write_le(p, width, value);
  vm_unlock(stripe);
  return AIR_INTERPRET_OK;
}

static AirInterpretStatus vm_atomic_load(AirBcVm *vm, uint64_t addr, unsigned width,
                                         uint64_t *value_out) {
  if (!value_out || (width != 1 && width != 2 && width != 4 && width != 8))
    return AIR_INTERPRET_INVALID;
  if (!range_ok(vm->mem_size, addr, width)) return AIR_INTERPRET_MEMORY_BOUNDS;
  const uint8_t *p = vm->mem_base + (size_t)addr;
  if ((addr % width) != 0) {
    *value_out = read_le(p, width);
    return AIR_INTERPRET_OK;
  }
#if defined(__GNUC__) || defined(__clang__)
  switch (width) {
  case 1: *value_out = __atomic_load_n((const uint8_t *)p, __ATOMIC_SEQ_CST); break;
  case 2: *value_out = __atomic_load_n((const uint16_t *)p, __ATOMIC_SEQ_CST); break;
  case 4: *value_out = __atomic_load_n((const uint32_t *)p, __ATOMIC_SEQ_CST); break;
  default: *value_out = __atomic_load_n((const uint64_t *)p, __ATOMIC_SEQ_CST); break;
  }
#else
  *value_out = read_le(p, width);
#endif
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_read(const AirBcVm *vm, uint64_t addr, void *dst, size_t len) {
  if (!vm || (len && !dst)) return AIR_INTERPRET_INVALID;
  if (!range_ok(vm->mem_size, addr, len)) return AIR_INTERPRET_MEMORY_BOUNDS;
  if (len) memcpy(dst, vm->mem_base + (size_t)addr, len);
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_write(AirBcVm *vm, uint64_t addr, const void *src, size_t len) {
  if (!vm || (len && !src)) return AIR_INTERPRET_INVALID;
  if (!range_ok(vm->mem_size, addr, len)) return AIR_INTERPRET_MEMORY_BOUNDS;
  if (len) memcpy(vm->mem_base + (size_t)addr, src, len);
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_load_scalar(const AirBcVm *vm,
                                      uint64_t addr,
                                      unsigned width,
                                      int is_signed,
                                      int is_volatile,
                                      uint64_t *out) {
  if (!vm || !out || (width != 1 && width != 2 && width != 4 && width != 8))
    return AIR_INTERPRET_INVALID;
  if (!range_ok(vm->mem_size, addr, width)) return AIR_INTERPRET_MEMORY_BOUNDS;
  if (is_volatile) atomic_thread_fence(memory_order_acquire);
  uint64_t raw = vm_mem_load(vm, (size_t)addr, width);
  if (is_volatile) atomic_signal_fence(memory_order_acq_rel);
  *out = is_signed ? sign_extend(raw, width) : raw;
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_store_scalar(AirBcVm *vm,
                                       uint64_t addr,
                                       unsigned width,
                                       int is_volatile,
                                       uint64_t val) {
  if (!vm || (width != 1 && width != 2 && width != 4 && width != 8))
    return AIR_INTERPRET_INVALID;
  if (!range_ok(vm->mem_size, addr, width)) return AIR_INTERPRET_MEMORY_BOUNDS;
  if (is_volatile) atomic_signal_fence(memory_order_acq_rel);
  vm_mem_store(vm, (size_t)addr, width, val);
  if (is_volatile) atomic_thread_fence(memory_order_release);
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_memcpy(AirBcVm *vm, uint64_t dst, uint64_t src, size_t len) {
  if (!vm) return AIR_INTERPRET_INVALID;
  if (!range_ok(vm->mem_size, dst, len) || !range_ok(vm->mem_size, src, len))
    return AIR_INTERPRET_MEMORY_BOUNDS;
  if (len) memmove(vm->mem_base + (size_t)dst, vm->mem_base + (size_t)src, len);
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_memset(AirBcVm *vm, uint64_t dst, uint8_t byte, size_t len) {
  if (!vm) return AIR_INTERPRET_INVALID;
  if (!range_ok(vm->mem_size, dst, len)) return AIR_INTERPRET_MEMORY_BOUNDS;
  if (len) memset(vm->mem_base + (size_t)dst, byte, len);
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_memcmp(const AirBcVm *vm,
                                 uint64_t lhs,
                                 uint64_t rhs,
                                 size_t len,
                                 int *cmp_out) {
  if (!vm || !cmp_out) return AIR_INTERPRET_INVALID;
  if (!range_ok(vm->mem_size, lhs, len) || !range_ok(vm->mem_size, rhs, len))
    return AIR_INTERPRET_MEMORY_BOUNDS;
  *cmp_out = len ? memcmp(vm->mem_base + (size_t)lhs, vm->mem_base + (size_t)rhs, len) : 0;
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_memchr(const AirBcVm *vm, uint64_t src, uint8_t needle,
                                 size_t len, uint64_t *match_out) {
  if (!vm || !match_out) return AIR_INTERPRET_INVALID;
  if (len && !range_ok(vm->mem_size, src, len)) return AIR_INTERPRET_MEMORY_BOUNDS;
  *match_out = 0;
  if (len) {
    const uint8_t *base = vm->mem_base + (size_t)src;
    const uint8_t *hit = memchr(base, needle, len);
    if (hit) *match_out = src + (uint64_t)(hit - base);
  }
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_strlen(const AirBcVm *vm, uint64_t src, uint64_t *len_out) {
  if (!vm || !len_out) return AIR_INTERPRET_INVALID;
  size_t at = (size_t)src, n = 0;
  while (at < vm->mem_size && vm->mem_base[at]) { at++; n++; }
  if (at >= vm->mem_size) return AIR_INTERPRET_MEMORY_BOUNDS;
  *len_out = n;
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_setjmp(AirBcVm *vm, uint64_t env_guest_addr, uint64_t *val_out) {
  if (!vm || !val_out || !vm->depth) return AIR_INTERPRET_INVALID;
  if (!range_ok(vm->mem_size, env_guest_addr, 8u)) return AIR_INTERPRET_MEMORY_BOUNDS;
  AirVmFrame *frames = (AirVmFrame *)vm->frames;
  AirVmFrame *fr = &frames[vm->depth - 1u];

  unsigned slot_idx = AIR_VM_MAX_JMP_BUFS;
  for (unsigned i = 0; i < AIR_VM_MAX_JMP_BUFS; ++i) {
    if (vm->jmp_bufs[i].active && vm->jmp_bufs[i].env_guest_addr == env_guest_addr) {
      slot_idx = i;
      break;
    }
    if (!vm->jmp_bufs[i].active && slot_idx == AIR_VM_MAX_JMP_BUFS)
      slot_idx = i;
  }
  if (slot_idx == AIR_VM_MAX_JMP_BUFS) return AIR_INTERPRET_NO_MEMORY;

  AirVmJmpBuf *jb = &vm->jmp_bufs[slot_idx];
  jmpbuf_clear(jb);
  jb->active = 1;
  jb->env_guest_addr = env_guest_addr;
  jb->depth = vm->depth;
  jb->block_idx = fr->block_idx;
  jb->next_val = fr->next_val;
  jb->call_dst = fr->call_dst;
  jb->guest_sp = vm->guest_sp;
  jb->stack_mark = vm->guest_sp;
  jb->nslots = (unsigned)fr->nslots;
  if (fr->nslots) {
    jb->slots = calloc(fr->nslots, sizeof *jb->slots);
    if (!jb->slots) {
      jmpbuf_clear(jb);
      return AIR_INTERPRET_NO_MEMORY;
    }
    memcpy(jb->slots, fr->slots, fr->nslots * sizeof *jb->slots);
  }
  /* Store the snapshot handle ID in guest memory as an opaque token. */
  write_le(vm->mem_base + (size_t)env_guest_addr, 8u, (uint64_t)(slot_idx + 1u));
  *val_out = 0;
  return AIR_INTERPRET_OK;
}

AirInterpretStatus air_vm_longjmp(AirBcVm *vm, uint64_t env_guest_addr, uint64_t val) {
  if (!vm) return AIR_INTERPRET_INVALID;
  if (!val) val = 1; /* Per C semantics longjmp(env, 0) delivers 1. */
  for (unsigned i = 0; i < AIR_VM_MAX_JMP_BUFS; ++i) {
    if (vm->jmp_bufs[i].active && vm->jmp_bufs[i].env_guest_addr == env_guest_addr) {
      vm->unwinding = 1;
      vm->unwind_env = env_guest_addr;
      vm->unwind_val = val;
      return AIR_INTERPRET_UNWIND;
    }
  }
  return AIR_INTERPRET_INVALID;
}

static AirInterpretStatus apply_unwind(AirBcVm *vm) {
  AirVmJmpBuf *jb = NULL;
  for (unsigned i = 0; i < AIR_VM_MAX_JMP_BUFS; ++i) {
    if (vm->jmp_bufs[i].active && vm->jmp_bufs[i].env_guest_addr == vm->unwind_env) {
      jb = &vm->jmp_bufs[i];
      break;
    }
  }
  if (!jb || !jb->depth || jb->depth > vm->depth) {
    vm->unwinding = 0;
    return AIR_INTERPRET_UNWIND;
  }
  AirVmFrame *frames = (AirVmFrame *)vm->frames;
  while (vm->depth > jb->depth) {
    --vm->depth;
    frame_clear(&frames[vm->depth]);
  }
  AirVmFrame *fr = &frames[vm->depth - 1u];
  fr->block_idx = jb->block_idx;
  fr->next_val = jb->next_val;
  fr->call_dst = jb->call_dst;
  if (jb->nslots == fr->nslots && fr->nslots && jb->slots)
    memcpy(fr->slots, jb->slots, fr->nslots * sizeof *fr->slots);
  vm->guest_sp = jb->guest_sp;
  if (jb->call_dst < fr->nscratch)
    fr->scratch[jb->call_dst] = vm->unwind_val;
  vm->unwinding = 0;
  return AIR_INTERPRET_OK;
}

/* Classify one fixed parameter exactly like the SysV x64 backend's incoming
 * loop (GP and SSE banks are independent; stack slots are 8 bytes). */
static void vm_classify_fixed_arg(const AirFunction *f, unsigned i,
                                  unsigned *gi, unsigned *xi, unsigned *st) {
  if (f->param_stack && f->param_stack[i].size) {
    AirStackArg m = f->param_stack[i];
    *st = air_sysv_arg_slot(*st, m.align);
    *st += (m.size + 7u) / 8u;
  } else if (f->param_f64 && f->param_f64[i]) {
    if (*xi < 8) {
      ++*xi;
    } else if (f->param_f64[i] == AIR_ARG_XMM128) {
      *st = (*st + 1u) & ~1u;
      *st += 2u;
    } else {
      ++*st;
    }
  } else {
    if (*gi < 6) ++*gi;
    else ++*st;
  }
}

/* Classify one outgoing call argument (same rules as the caller loop). */
static void vm_classify_call_arg(const AirCallArg *ca,
                                 unsigned *gi, unsigned *xi, unsigned *st) {
  if (ca->on_stack.size) {
    *st = air_sysv_arg_slot(*st, ca->on_stack.align);
    *st += (ca->on_stack.size + 7u) / 8u;
  } else if (ca->is_f64) {
    if (*xi < 8) {
      ++*xi;
    } else if (ca->is_f64 == AIR_ARG_XMM128) {
      *st = (*st + 1u) & ~1u;
      *st += 2u;
    } else {
      ++*st;
    }
  } else {
    if (*gi < 6) ++*gi;
    else ++*st;
  }
}

/* Reserve and fill the SysV outgoing argument block for one call. The block
 * lives immediately below the current guest stack pointer and is laid out as
 *   [0,16)             return-address hole (never written)
 *   [16, 16+slots*8)   stack arguments in ABI order
 * On success vm->guest_sp is the block base and *bytes_out its size; the
 * caller restores guest_sp after the callee returns. */
static AirInterpretStatus vm_prepare_call_block(AirBcVm *vm,
                                                const AirCallArg *metas,
                                                const uint64_t *vals,
                                                size_t nargs,
                                                int need_va_scratch,
                                                uint64_t *bytes_out,
                                                uint64_t *sret_home_out) {
  *bytes_out = 0;
  if (sret_home_out) *sret_home_out = 0;
  unsigned gi = 0, xi = 0, st = 0;
  unsigned alignment = 16, budget = 0;
  for (size_t j = 0; j < nargs; ++j) {
    if (metas[j].on_stack.size &&
        (metas[j].is_f64 || !air_sysv_stack_arg_budget(metas[j].on_stack, &budget)))
      return AIR_INTERPRET_INVALID;
    vm_classify_call_arg(&metas[j], &gi, &xi, &st);
    if (metas[j].on_stack.size && metas[j].on_stack.align > alignment)
      alignment = metas[j].on_stack.align;
  }
  if (!st && !need_va_scratch && !sret_home_out) return AIR_INTERPRET_OK;
  if (need_va_scratch && !st) st = 1; /* overflow_arg_area stays writable */
  size_t block = align_up(16u + (size_t)st * 8u, 16u);
  size_t sret_bytes = sret_home_out ? 32u : 0u;
  size_t total = block + sret_bytes;
  if (vm->guest_sp < vm->stack_floor + total)
    return AIR_INTERPRET_MEMORY_BOUNDS;
  uint64_t saved = vm->guest_sp;
  /* base+16 is ABI slot zero, after a synthetic return-address hole.
   * Include the high-end padding in the restored size on every exit. */
  total += (size_t)((saved - total + 16u) & (alignment - 1u));
  if (vm->guest_sp < vm->stack_floor + total)
    return AIR_INTERPRET_MEMORY_BOUNDS;
  vm->guest_sp -= total;
  uint64_t base = vm->guest_sp;
  memset(vm->mem_base + (size_t)base, 0, total);
  if (sret_home_out) *sret_home_out = base + block;

  gi = xi = st = 0;
  for (size_t j = 0; j < nargs; ++j) {
    const AirCallArg *ca = &metas[j];
    if (ca->on_stack.size) {
      st = air_sysv_arg_slot(st, ca->on_stack.align);
      for (unsigned k = 0; k < ca->on_stack.size;) {
        unsigned rem = ca->on_stack.size - k;
        unsigned width = rem >= 8 ? 8u : rem >= 4 ? 4u : rem >= 2 ? 2u : 1u;
        uint64_t word = 0;
        AirInterpretStatus rd = air_vm_load_scalar(vm, vals[j] + k, width, 0, 0, &word);
        if (rd != AIR_INTERPRET_OK) {
          vm->guest_sp = saved;
          return rd;
        }
        write_le(vm->mem_base + (size_t)(base + 16u + (uint64_t)st * 8u + k), width, word);
        k += width;
      }
      st += (ca->on_stack.size + 7u) / 8u;
    } else if (ca->is_f64) {
      if (xi < 8) { ++xi; continue; }
      if (ca->is_f64 == AIR_ARG_XMM128) {
        st = (st + 1u) & ~1u;
        for (unsigned k = 0; k < 2; ++k) {
          uint64_t word = 0;
          AirInterpretStatus rd = air_vm_load_scalar(vm, vals[j] + k * 8u, 8, 0, 0, &word);
          if (rd != AIR_INTERPRET_OK) { vm->guest_sp = saved; return rd; }
          write_le(vm->mem_base + (size_t)(base + 16u + (uint64_t)st * 8u + k * 8u), 8, word);
        }
        st += 2u;
      } else {
        write_le(vm->mem_base + (size_t)(base + 16u + (uint64_t)st * 8u), 8, vals[j]);
        ++st;
      }
    } else {
      if (gi < 6) { ++gi; continue; }
      write_le(vm->mem_base + (size_t)(base + 16u + (uint64_t)st * 8u), 8, vals[j]);
      ++st;
    }
  }
  *bytes_out = total;
  return AIR_INTERPRET_OK;
}

static int vm_frame_init(AirBcVm *vm, AirVmFrame *fr, unsigned fn_idx,
                         const uint64_t *args, size_t argc,
                         const AirCallArg *metas, uint64_t sret_dst,
                         uint64_t outgoing_stack) {
  const AirFunction *f = vm->func_table[fn_idx].fn;
  const AirVmFuncEntry *entry = &vm->func_table[fn_idx];
  unsigned max_local = entry->max_local;
  /* Assign every logical field directly instead of clearing first: this runs
   * on each call and the buffers (and their capacities) stay valid. */
  fr->fn_idx = fn_idx;
  fr->block_idx = 0;
  fr->next_val = f->block[0].start;
  fr->call_dst = 0;
  fr->is_try_frame = 0;
  fr->try_pad_addr = 0;
  fr->va_reg_save = 0;
  fr->pin_homes = 0;
  memset(fr->pin_words, 0, sizeof fr->pin_words);
  fr->entry_sp = vm->guest_sp;
  /* AIR locals use negative offsets from the logical frame base, which is
   * the top of the frame (the incoming stack pointer), matching the native
   * backends' rbp-relative home convention and AirFunction.frame_size. */
  fr->frame_base = vm->guest_sp;
  fr->outgoing_stack = outgoing_stack;
  fr->sret_dst = sret_dst;

  /* Classification and frame geometry were computed once at registration. */
  fr->va_gp = entry->va_gp;
  fr->va_sse = entry->va_sse;
  fr->va_stack = entry->va_stack;

  size_t va_bytes = entry->uses_va_start ? 176u : 0u;
  size_t pin_bytes = entry->pin_bytes;
  size_t total = entry->frame_total;
  if (total) {
    if (vm->guest_sp < vm->stack_floor + total) return 0;
    vm->guest_sp -= total;
  }
  if (pin_bytes) fr->pin_homes = vm->guest_sp;
  if (va_bytes) fr->va_reg_save = vm->guest_sp + pin_bytes;
  fr->pin_words[5] = fr->frame_base; /* modeled RBP */

  /* Build the SysV register image for va_arg traversal: only registers the
   * fixed parameters did not consume hold the variadic tail, exactly like
   * the native prologue's reg_save_area. */
  if (va_bytes) {
    memset(vm->mem_base + (size_t)fr->va_reg_save, 0, va_bytes);
    unsigned g = fr->va_gp, x = fr->va_sse;
    for (size_t i = f->argc; i < argc; ++i) {
      uint64_t val = args ? args[i] : 0;
      /* A MEMORY-class vararg takes no GP or SSE register: its pointer
       * on the VM operand stack is not an implicit pointer argument. */
      if (metas[i].on_stack.size) continue;
      if (metas[i].is_f64) {
        if (x < 8) {
          write_le(vm->mem_base + (size_t)(fr->va_reg_save + 48u + (uint64_t)x * 16u), 8, val);
          ++x;
        }
      } else if (g < 6) {
        write_le(vm->mem_base + (size_t)(fr->va_reg_save + (uint64_t)g * 8u), 8, val);
        ++g;
      }
    }
  }

  /* Grow the reusable per-depth buffers only when this callee needs more
   * than a previous callee at the same depth left behind. */
  if (argc > fr->args_cap) {
    uint64_t *grown = realloc(fr->args, argc * sizeof *grown);
    if (!grown) goto fail;
    fr->args = grown;
    fr->args_cap = argc;
  }
  if (max_local > fr->scratch_cap) {
    uint64_t *grown = realloc(fr->scratch, max_local * sizeof *grown);
    if (!grown) goto fail;
    fr->scratch = grown;
    fr->scratch_cap = max_local;
  }
  if (f->nvars > fr->slots_cap) {
    AirVmSlot *grown = realloc(fr->slots, f->nvars * sizeof *grown);
    if (!grown) goto fail;
    fr->slots = grown;
    fr->slots_cap = f->nvars;
  }
  fr->nargs = argc;
  fr->nscratch = max_local;
  fr->nslots = f->nvars;
  if (argc && args) memcpy(fr->args, args, argc * sizeof *fr->args);
  if (f->param_stack && outgoing_stack) {
    /* AIR_ARG for a by-value parameter denotes the callee's writable
     * stack copy, never the caller's possibly unaligned source object. */
    unsigned g = 0, x = 0, slot = 0;
    for (unsigned i = 0; i < f->argc; ++i) {
      if (metas[i].on_stack.size) {
        unsigned first = air_sysv_arg_slot(slot, metas[i].on_stack.align);
        fr->args[i] = fr->entry_sp + 16u + (uint64_t)first * 8u;
      }
      vm_classify_call_arg(&metas[i], &g, &x, &slot);
    }
  }
  /* Slots carry an initialized flag, so stale words from a previous
   * activation must be cleared. Scratch entries are written before they are
   * read by valid AIR (block-local SSA); stale words are never observable. */
  if (f->nvars) memset(fr->slots, 0, f->nvars * sizeof *fr->slots);
  return 1;

fail:
  {
    uint64_t saved_sp = fr->entry_sp;
    frame_clear(fr);
    vm->guest_sp = saved_sp;
    return 0;
  }
}

static void vm_bump_exec(AirVmFuncEntry *e) {
#if defined(__GNUC__) || defined(__clang__)
  __atomic_add_fetch(&e->exec_count, 1u, __ATOMIC_RELAXED);
#else
  ++e->exec_count;
#endif
}

/* Acquire/release publication of compiled entries. A thread that observes a
 * non-NULL entry is guaranteed to see the code the compiler published. */
#if defined(__GNUC__) || defined(__clang__)
static AirVmCompiledFn vm_entry_load(const AirVmFuncEntry *e) {
  return __atomic_load_n(&e->compiled_entry, __ATOMIC_ACQUIRE);
}
static void vm_entry_store(AirVmFuncEntry *e, AirVmCompiledFn entry) {
  __atomic_store_n(&e->compiled_entry, entry, __ATOMIC_RELEASE);
}
#else
static AirVmCompiledFn vm_entry_load(const AirVmFuncEntry *e) { return e->compiled_entry; }
static void vm_entry_store(AirVmFuncEntry *e, AirVmCompiledFn entry) { e->compiled_entry = entry; }
#endif

static int maybe_try_jit(AirBcVm *vm, unsigned fn_idx) {
  AirVmFuncEntry *e = &vm->func_table[fn_idx];
  /* INTERPRET mode is the hot reject path for pure-C11 hosts. */
  if (vm->mode == AIR_VM_MODE_INTERPRET) return 0;
  if (vm_entry_load(e)) return 1;
  if (e->import_idx != AIR_VM_IMPORT_NONE || !e->fn) return 0;
  if (!vm->jit_compile || !air_vm_host_supports_jit()) return 0;

  /* Always serialize compilation/publication through jit_lock: the number of
   * attached threads is dynamic, so "currently single-threaded" cannot justify
   * bypassing the lock. Exactly one compiler per function, then an atomic
   * publish; other threads reuse the published entry or stay interpreted.
   * A JIT callback must not re-enter the same VM's tiering APIs. */
  if (vm->mode == AIR_VM_MODE_AUTO &&
      VM_ATOMIC_LOAD(&e->exec_count) < e->hot_threshold)
    return 0;
  vm_lock((AirVmLock *)vm->shared->jit_lock);
  int hit = 0;
  if (vm_entry_load(e)) {
    hit = 1;
  } else if (!e->jit_attempted) {
    e->jit_attempted = 1;
    AirVmCompiledFn compiled = NULL;
    void *handle = NULL;
    AirInterpretStatus st = vm->jit_compile(vm->jit_ctx, e->fn, fn_idx, &compiled, &handle);
    if (st == AIR_INTERPRET_OK && compiled) {
      e->jit_handle = handle;
      vm_entry_store(e, compiled);
      hit = 1;
    }
  }
  vm_unlock((AirVmLock *)vm->shared->jit_lock);
  return hit;
}

static AirInterpretStatus vm_consume_fuel(AirBcVm *vm, int bounded) {
  if (!bounded) return AIR_INTERPRET_OK;
  if (!vm->fuel_remaining) return AIR_INTERPRET_FUEL_EXHAUSTED;
  --vm->fuel_remaining;
  return AIR_INTERPRET_OK;
}

/* Move an aggregate result from the callee's padded buffer into the caller's
 * result home, copying only the lanes the SysV ABI actually defines. */
static AirInterpretStatus vm_copy_sret(AirBcVm *vm, unsigned abi,
                                       uint64_t src, uint64_t dst) {
  unsigned x87 = air_x87_result_slots(abi);
  uint8_t buf[64];
  if (x87) {
    for (unsigned j = 0; j < x87; ++j) {
      AirInterpretStatus st = air_vm_read(vm, src + j * 16u, buf, 10);
      if (st != AIR_INTERPRET_OK) return st;
      st = air_vm_write(vm, dst + j * 16u, buf, 10);
      if (st != AIR_INTERPRET_OK) return st;
    }
    return AIR_INTERPRET_OK;
  }
  if (air_x64_vec_abi_bytes(abi)) {
    unsigned n=air_x64_vec_abi_bytes(abi);
    AirInterpretStatus st = air_vm_read(vm, src, buf, n);
    if (st != AIR_INTERPRET_OK) return st;
    return air_vm_write(vm, dst, buf, n);
  }
  for (unsigned j = 0; j < 2; ++j, abi >>= 2) {
    unsigned cls = abi & 3u;
    if (cls != AIR_ABI_INTEGER && cls != AIR_ABI_SSE) continue;
    AirInterpretStatus st = air_vm_read(vm, src + j * 8u, buf, 8);
    if (st != AIR_INTERPRET_OK) return st;
    st = air_vm_write(vm, dst + j * 8u, buf, 8);
    if (st != AIR_INTERPRET_OK) return st;
  }
  return AIR_INTERPRET_OK;
}

/* Entry-point argument metadata: fixed parameters use the function's own ABI
 * description; a variadic tail is integer-classed (AIR_CALL sites carry exact
 * per-argument classes instead). */
static void vm_entry_metas(const AirFunction *f, size_t argc, AirCallArg *metas) {
  for (size_t i = 0; i < argc; ++i) {
    AirCallArg m = {0};
    if (i < f->argc) {
      if (f->param_stack && f->param_stack[i].size) m.on_stack = f->param_stack[i];
      if (f->param_f64 && f->param_f64[i]) m.is_f64 = f->param_f64[i];
    }
    metas[i] = m;
  }
}

AirInterpretStatus air_vm_exec(AirBcVm *vm,
                               unsigned entry,
                               const uint64_t *args,
                               size_t argc,
                               uint64_t fuel,
                               uint64_t *result,
                               uint64_t *fuel_used) {
  if (!vm) return AIR_INTERPRET_INVALID;
  vm->diagnostic[0] = 0;
  if (!result || entry >= vm->nfuncs || (argc && !args))
    return AIR_INTERPRET_INVALID;

  AirVmFuncEntry *ee = &vm->func_table[entry];
  if (ee->import_idx == AIR_VM_IMPORT_NONE && !ee->fn) return AIR_INTERPRET_INVALID;
  unsigned declared = ee->fn ? ee->fn->argc : ee->argc;
  if (!ee->is_vararg && argc != declared) return AIR_INTERPRET_INVALID;
  if (ee->is_vararg && argc < declared) return AIR_INTERPRET_INVALID;

  int bounded = (fuel != 0);
  vm->fuel_remaining = fuel;
  vm->unwinding = 0;
  vm->last_jit_hits = 0;
  vm->last_interp_calls = 0;

  vm_bump_exec(ee);
  if (ee->import_idx != AIR_VM_IMPORT_NONE) {
    uint64_t import_result = 0;
    AirInterpretStatus ist = vm_consume_fuel(vm, bounded);
    if (ist != AIR_INTERPRET_OK) return ist;
    ist = air_vm_call_import(vm, (unsigned)ee->import_idx, args, argc, &import_result);
    if (ist != AIR_INTERPRET_OK) return ist;
    *result = import_result;
    if (fuel_used && bounded) *fuel_used = fuel - vm->fuel_remaining;
    return AIR_INTERPRET_OK;
  }
  if (maybe_try_jit(vm, entry)) {
    ++vm->last_jit_hits;
    return vm_entry_load(ee)(vm, args, argc, result);
  }
  ++vm->last_interp_calls;

  AirVmFrame *frames = (AirVmFrame *)vm->frames;
  unsigned base_depth = vm->depth;
  if (vm->depth >= vm->max_depth) return AIR_INTERPRET_CALL_DEPTH;

  /* Reserve a caller-style argument block above the entry frame so positive
   * AIR_FRAME_ADDR offsets and the va_list overflow pointer stay writable,
   * and an aggregate-result home when the entry returns in registers. */
  enum { INLINE_ENTRY_ARGS = 16 };
  AirCallArg inline_metas[INLINE_ENTRY_ARGS];
  AirCallArg *metas = argc > INLINE_ENTRY_ARGS
                    ? calloc(argc, sizeof *metas) : inline_metas;
  if (argc > INLINE_ENTRY_ARGS && !metas) return AIR_INTERPRET_NO_MEMORY;
  vm_entry_metas(ee->fn, argc, metas);
  uint64_t block_bytes = 0, sret_home = 0;
  AirInterpretStatus prep = vm_prepare_call_block(
      vm, metas, args, argc, ee->uses_va_start, &block_bytes,
      ee->fn->sysv_ret_abi ? &sret_home : NULL);
  if (prep != AIR_INTERPRET_OK) {
    if (metas != inline_metas) free(metas);
    return prep;
  }
  uint64_t saved_sp = vm->guest_sp + block_bytes;
  int ok = vm_frame_init(vm, &frames[vm->depth], entry, args, argc, metas,
                         sret_home, block_bytes);
  if (metas != inline_metas) free(metas);
  if (!ok) {
    vm->guest_sp = saved_sp;
    return AIR_INTERPRET_NO_MEMORY;
  }
  ++vm->depth;

  AirInterpretStatus status = AIR_INTERPRET_OK;
  /* INTERPRET mode can never promote, so skip the per-call tiering check. */
  int jit_possible = vm->mode != AIR_VM_MODE_INTERPRET;

  while (vm->depth > base_depth) {
    AirVmFrame *fr = &frames[vm->depth - 1u];
    const AirVmFuncEntry *fe = &vm->func_table[fr->fn_idx];
    const AirFunction *f = fe->fn;
    const AirBlock *b = &f->block[fr->block_idx];
    int called = 0;
    /* Block-invariant values hoisted out of the per-value loop: the block
     * descriptor lives in the immutable function, and a callee can only
     * reallocate its own (deeper) frame, never this one. */
    const AirValue *vals = f->v;
    const int8_t *arity_tab = fe->arity;
    uint64_t *scratch = fr->scratch;
    const unsigned bstart = b->start, bend = b->end;

    for (unsigned i = fr->next_val; i < bend; ++i) {
      status = vm_consume_fuel(vm, bounded);
      if (status != AIR_INTERPRET_OK) goto cleanup;

      const AirValue *v = &vals[i];
      int arity = arity_tab[i];
      if (arity < 0) {
        vm_diag(vm, "unsupported value %u opcode %d (%s)", i, (int)v->op,
                air_opcode_name(v->op));
        status = AIR_INTERPRET_UNSUPPORTED;
        goto cleanup;
      }
      if ((arity > 0 && (v->a < bstart || v->a >= bend)) ||
          (arity > 1 && (v->b < bstart || v->b >= bend)) ||
          (arity > 2 && (v->c < bstart || v->c >= bend))) {
        status = AIR_INTERPRET_INVALID;
        goto cleanup;
      }
      uint64_t a = arity > 0 ? scratch[v->a - bstart] : 0;
      if (v->op == AIR_CALL) {
        if (!f->calls || v->aux >= f->ncalls) { status = AIR_INTERPRET_INVALID; goto cleanup; }
        if (!f->calls[v->aux].is_short) {
          /* Indirect callee operand is tracked in AirCall, not air_mode_arity(). */
          if (v->a < bstart || v->a >= bend) {
            status = AIR_INTERPRET_INVALID;
            goto cleanup;
          }
          a = scratch[v->a - bstart];
        }
      }
      uint64_t rhs = arity > 1 ? scratch[v->b - bstart] : 0;
      uint64_t c = arity > 2 ? scratch[v->c - bstart] : 0;
      uint64_t x = 0;

      switch (v->op) {
      case AIR_NOP:
        break;
      case AIR_ARG:
        if (v->imm >= fr->nargs) { status = AIR_INTERPRET_INVALID; goto cleanup; }
        x = fr->args[v->imm];
        break;
      case AIR_IMM:
        x = v->imm;
        break;
      case AIR_COPY:
        x = a;
        break;
      case AIR_VGET:
        if (v->imm >= fr->nslots || !fr->slots[v->imm].initialized) {
          status = AIR_INTERPRET_UNINITIALIZED;
          goto cleanup;
        }
        x = fr->slots[v->imm].word;
        /* Fuse a local, adjacent scalar compare only when at least one
         * operand is this VGET and both operands have been produced. Keep
         * the actual operand order (not slot value first) and charge each
         * original instruction before computing its result. */
        if (i + 1u < bend && i + 1u < f->nv) {
          const AirValue *cmp = &vals[i + 1u];
          if (cmp->op == AIR_ICMP && (cmp->a == i || cmp->b == i) &&
              cmp->a >= bstart && cmp->a <= i &&
              cmp->b >= bstart && cmp->b <= i) {
            scratch[i - bstart] = x;
            status = vm_consume_fuel(vm, bounded);
            if (status != AIR_INTERPRET_OK) goto cleanup;
            scratch[i + 1u - bstart] =
                vm_eval_icmp((AirCc)cmp->aux, scratch[cmp->a - bstart],
                             scratch[cmp->b - bstart]);
            ++i;
            continue;
          }
        }
        break;
      case AIR_VSET:
        if (v->imm >= fr->nslots) { status = AIR_INTERPRET_INVALID; goto cleanup; }
        fr->slots[v->imm].word = a;
        fr->slots[v->imm].initialized = 1;
        break;
      case AIR_FRAME_ADDR:
        x = fr->frame_base + (uint64_t)(int64_t)v->imm;
        break;
      case AIR_STACK_SAVE:
        x = vm->guest_sp;
        break;
      case AIR_STACK_RESTORE:
        if (a < vm->stack_floor || a > vm->mem_size) {
          status = AIR_INTERPRET_MEMORY_BOUNDS;
          goto cleanup;
        }
        vm->guest_sp = a;
        break;
      case AIR_STACK_ALLOC: {
        size_t sz = (size_t)a;
        size_t al = (v->aux > 0) ? (size_t)v->aux : 16u;
        if (al < 8u) al = 8u;
        uint64_t sp = vm->guest_sp;
        if (sz > sp || sp - sz < vm->stack_floor) {
          status = AIR_INTERPRET_MEMORY_BOUNDS;
          goto cleanup;
        }
        sp -= sz;
        sp &= ~((uint64_t)al - 1u);
        if (sp < vm->stack_floor) {
          status = AIR_INTERPRET_MEMORY_BOUNDS;
          goto cleanup;
        }
        memset(vm->mem_base + (size_t)sp, 0, sz);
        vm->guest_sp = sp;
        x = sp;
        break;
      }
      case AIR_SYSV_VA_START: {
        if (!f->is_vararg || !fr->va_reg_save) {
          status = AIR_INTERPRET_UNSUPPORTED;
          goto cleanup;
        }
        uint64_t pair = ((uint64_t)(48u + fr->va_sse * 16u) << 32) |
                        (uint64_t)(fr->va_gp * 8u);
        status = air_vm_store_scalar(vm, a, 8, 0, pair);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        status = air_vm_store_scalar(vm, a + 8u, 8, 0,
            fr->frame_base + 16u + (uint64_t)fr->va_stack * 8u);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        status = air_vm_store_scalar(vm, a + 16u, 8, 0, fr->va_reg_save);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        break;
      }
      case AIR_PIN_GET:
        x = ((unsigned)v->aux == 4u)
            ? vm->guest_sp
            : fr->pin_words[(unsigned)v->aux & 31u];
        break;
      case AIR_PIN_SET:
        fr->pin_words[(unsigned)v->aux & 31u] = a;
        for (int p = 0; p < f->npins; ++p)
          if (f->pin_regs[p] == (int)v->aux && fr->pin_homes)
            write_le(vm->mem_base + (size_t)(fr->pin_homes + (uint64_t)p * 8u), 8, a);
        break;
      case AIR_PIN_ADDR: {
        if (!fr->pin_homes || (unsigned)v->aux >= (unsigned)f->npins) {
          status = AIR_INTERPRET_UNSUPPORTED;
          goto cleanup;
        }
        unsigned p = (unsigned)v->aux;
        write_le(vm->mem_base + (size_t)(fr->pin_homes + (uint64_t)p * 8u), 8,
                 fr->pin_words[(unsigned)f->pin_regs[p] & 31u]);
        x = fr->pin_homes + (uint64_t)p * 8u;
        break;
      }
      case AIR_BOUNDS_CHECK: {
        unsigned w = (v->aux > 0) ? (unsigned)v->aux : 1u;
        if (!range_ok(vm->mem_size, a, w)) {
          status = AIR_INTERPRET_MEMORY_BOUNDS;
          goto cleanup;
        }
        x = a;
        break;
      }
      case AIR_SEG_LOAD: {
        uint64_t base = v->aux ? vm->seg_base_gs : vm->seg_base_fs;
        if (!base) {
          vm_diag(vm, "AIR_SEG_LOAD: no guest %s segment base", v->aux ? "GS" : "FS");
          status = AIR_INTERPRET_UNSUPPORTED;
          goto cleanup;
        }
        unsigned w = air_int_width(v->type);
        w = w ? w / 8u : 8u;
        status = air_vm_load_scalar(vm, base + (uint64_t)(int64_t)v->imm, w,
                                    air_int_signed(v->type), 0, &x);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        break;
      }
      case AIR_X64_SEG_LOAD: {
        uint64_t base = v->imm ? vm->seg_base_gs : vm->seg_base_fs;
        if (!base) {
          vm_diag(vm, "AIR_X64_SEG_LOAD: no guest %s segment base", v->imm ? "GS" : "FS");
          status = AIR_INTERPRET_UNSUPPORTED;
          goto cleanup;
        }
        status = air_vm_load_scalar(vm, base + a, (unsigned)v->aux & 15u,
                                    (v->aux & 16) != 0, 0, &x);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        break;
      }
      case AIR_X64_SEG_STORE: {
        uint64_t base = v->imm ? vm->seg_base_gs : vm->seg_base_fs;
        if (!base) {
          vm_diag(vm, "AIR_X64_SEG_STORE: no guest %s segment base", v->imm ? "GS" : "FS");
          status = AIR_INTERPRET_UNSUPPORTED;
          goto cleanup;
        }
        status = air_vm_store_scalar(vm, base + a, (unsigned)v->aux & 15u, 0, rhs);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        break;
      }
      case AIR_LOAD: {
        unsigned w = (unsigned)v->aux & 15u;
        int is_signed = ((v->aux & 16) != 0) || air_int_signed(v->type);
        int is_vol = air_mem_is_volatile(v);
        status = air_vm_load_scalar(vm, a, w, is_signed, is_vol, &x);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        break;
      }
      case AIR_STORE: {
        unsigned w = (unsigned)v->aux & 15u;
        int is_vol = air_mem_is_volatile(v);
        status = air_vm_store_scalar(vm, a, w, is_vol, rhs);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        break;
      }
      case AIR_MEMCPY_SMALL:
        status = air_vm_memcpy(vm, a, rhs, (size_t)v->imm);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        x = a;
        break;
      case AIR_MEMSET_SMALL:
        status = air_vm_memset(vm, a, (uint8_t)v->aux, (size_t)v->imm);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        x = a;
        break;
      case AIR_MEMCMP_SMALL: {
        int cmp = 0;
        status = air_vm_memcmp(vm, a, rhs, (size_t)v->imm, &cmp);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        x = cmp == 0 ? 0u : 1u;
        break;
      }
      case AIR_MEMCHR: {
        uint64_t match = 0;
        status = air_vm_memchr(vm, a, (uint8_t)rhs, (size_t)c, &match);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        x = match;
        break;
      }
      case AIR_STRLEN: {
        uint64_t len = 0;
        status = air_vm_strlen(vm, a, &len);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        x = len;
        break;
      }
      case AIR_V128_BIN_MEM: {
        uint8_t lhs[16], rvec[16], out[16];
        status = air_vm_read(vm, rhs, lhs, sizeof lhs);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        status = air_vm_read(vm, c, rvec, sizeof rvec);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        vm_v128_bin((unsigned)v->aux, lhs, rvec, out);
        status = air_vm_write(vm, a, out, sizeof out);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        x = a;
        break;
      }
      case AIR_V128_LANE_MEM: {
        unsigned lane = (unsigned)v->aux & ~(unsigned)AIR_LANE_ACCUMULATE;
        if (lane == AIR_LANE_PAIR_ADD64 || lane == AIR_LANE_PAIR_MUL32) {
          /* Native-only experimental modes; do not silently interpret as min/max. */
          status = AIR_INTERPRET_UNSUPPORTED;
          goto cleanup;
        }
        if (lane == AIR_LANE_SPLAT) {
          unsigned w = (unsigned)v->imm;
          uint8_t sbuf[8] = {0}, dbuf[16] = {0};
          status = air_vm_read(vm, rhs, sbuf, w);
          if (status != AIR_INTERPRET_OK) goto cleanup;
          for (unsigned off = 0; off < 16; off += w) memcpy(dbuf + off, sbuf, w);
          status = air_vm_write(vm, a, dbuf, 16);
          if (status != AIR_INTERPRET_OK) goto cleanup;
          x = a;
          break;
        }
        if (lane == AIR_LANE_WIDEN_Z || lane == AIR_LANE_WIDEN_S ||
            lane == AIR_LANE_NARROW) {
          unsigned sw = (unsigned)(v->imm & 15u), dw = (unsigned)((v->imm >> 4) & 15u);
          unsigned n = 16u / (lane == AIR_LANE_NARROW ? sw : dw);
          uint8_t sbuf[16] = {0}, dbuf[16] = {0};
          status = air_vm_read(vm, rhs, sbuf, n * sw);
          if (status != AIR_INTERPRET_OK) goto cleanup;
          for (unsigned k = 0; k < n; ++k) {
            uint64_t val = read_le(sbuf + k * sw, sw);
            if (lane == AIR_LANE_WIDEN_S) val = sign_extend(val, sw);
            memcpy(dbuf + k * dw, &val, dw);
          }
          status = air_vm_write(vm, a, dbuf, n * dw);
          if (status != AIR_INTERPRET_OK) goto cleanup;
          x = a;
          break;
        }
        uint8_t base[16], rvec[16], out[16];
        int accumulate = ((unsigned)v->aux & AIR_LANE_ACCUMULATE) != 0;
        status = air_vm_read(vm, accumulate ? a : rhs, base, sizeof base);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        status = air_vm_read(vm, accumulate ? rhs : c, rvec, sizeof rvec);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        vm_v128_lane((unsigned)v->aux, (unsigned)v->imm, base, rvec, out);
        status = air_vm_write(vm, a, out, sizeof out);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        x = a;
        break;
      }
      case AIR_V256_LANE_MEM: {
        unsigned lane = (unsigned)v->aux & ~(unsigned)AIR_LANE_ACCUMULATE;
        if (lane == AIR_LANE_SPLAT) {
          unsigned w = (unsigned)v->imm;
          uint8_t sbuf[8] = {0}, dbuf[32] = {0};
          status = air_vm_read(vm, rhs, sbuf, w);
          if (status != AIR_INTERPRET_OK) goto cleanup;
          for (unsigned off = 0; off < 32; off += w) memcpy(dbuf + off, sbuf, w);
          status = air_vm_write(vm, a, dbuf, 32);
          if (status != AIR_INTERPRET_OK) goto cleanup;
          x = a;
          break;
        }
        if (lane == AIR_LANE_WIDEN_Z || lane == AIR_LANE_WIDEN_S ||
            lane == AIR_LANE_NARROW) {
          unsigned sw = (unsigned)(v->imm & 15u), dw = (unsigned)((v->imm >> 4) & 15u);
          unsigned n = 32u / (lane == AIR_LANE_NARROW ? sw : dw);
          uint8_t sbuf[32] = {0}, dbuf[32] = {0};
          status = air_vm_read(vm, rhs, sbuf, n * sw);
          if (status != AIR_INTERPRET_OK) goto cleanup;
          for (unsigned k = 0; k < n; ++k) {
            uint64_t val = read_le(sbuf + k * sw, sw);
            if (lane == AIR_LANE_WIDEN_S) val = sign_extend(val, sw);
            memcpy(dbuf + k * dw, &val, dw);
          }
          status = air_vm_write(vm, a, dbuf, n * dw);
          if (status != AIR_INTERPRET_OK) goto cleanup;
          x = a;
          break;
        }
        uint8_t base[32], rvec[32], out[32];
        int accumulate = ((unsigned)v->aux & AIR_LANE_ACCUMULATE) != 0;
        status = air_vm_read(vm, accumulate ? a : rhs, base, sizeof base);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        status = air_vm_read(vm, accumulate ? rhs : c, rvec, sizeof rvec);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        vm_v256_lane((unsigned)v->aux, (unsigned)v->imm, base, rvec, out);
        status = air_vm_write(vm, a, out, sizeof out);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        x = a;
        break;
      }
      case AIR_X64_V256_CMP: {
        uint8_t lhs[32], rvec[32], out[32];
        status = air_vm_read(vm, rhs, lhs, sizeof lhs);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        status = air_vm_read(vm, c, rvec, sizeof rvec);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        vm_v128_cmp((unsigned)v->aux, lhs, rvec, out);
        vm_v128_cmp((unsigned)v->aux, lhs + 16, rvec + 16, out + 16);
        status = air_vm_write(vm, a, out, sizeof out);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        x = a;
        break;
      }
      case AIR_X64_V256_MOVEMASK: {
        uint8_t src[32];
        status = air_vm_read(vm, a, src, sizeof src);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        x = vm_v128_movemask(src) | (vm_v128_movemask(src + 16) << 16);
        break;
      }
      case AIR_X64_V128_CMP: {
        uint8_t lhs[16], rvec[16], out[16];
        status = air_vm_read(vm, rhs, lhs, sizeof lhs);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        status = air_vm_read(vm, c, rvec, sizeof rvec);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        vm_v128_cmp((unsigned)v->aux, lhs, rvec, out);
        status = air_vm_write(vm, a, out, sizeof out);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        x = a;
        break;
      }
      case AIR_X64_V128_MOVEMASK: {
        uint8_t src[16];
        status = air_vm_read(vm, a, src, sizeof src);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        uint64_t mm = vm_v128_movemask(src);
        x = v->aux == 1 ? (uint64_t)__builtin_popcount((unsigned)mm) : mm;
        break;
      }
      case AIR_X64_V128_SHR_BYTES: {
        uint8_t src[16], out[16];
        status = air_vm_read(vm, rhs, src, sizeof src);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        vm_v128_shr_bytes((unsigned)v->aux, src, out);
        status = air_vm_write(vm, a, out, sizeof out);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        x = a;
        break;
      }
      case AIR_X64_V128_MOVNTDQ: {
        uint8_t src[16];
        status = air_vm_read(vm, rhs, src, sizeof src);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        status = air_vm_write(vm, a, src, sizeof src);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        break;
      }
      case AIR_ATOMIC_RMW: {
        AirRmw rmw = air_rmw_decode(v->aux);
        if (!air_rmw_width_valid(rmw.bytes) || !air_rmw_op_valid(rmw.op)) {
          status = AIR_INTERPRET_INVALID;
          goto cleanup;
        }
        uint64_t old = 0;
        status = vm_atomic_rmw(vm, a, rmw.bytes, rmw.op, rhs, &old);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        x = rmw.signed_old ? sign_extend(old, rmw.bytes) : old;
        break;
      }
      case AIR_ATOMIC_CAS: {
        unsigned w = (unsigned)v->aux;
        if (w != 1 && w != 2 && w != 4 && w != 8) {
          status = AIR_INTERPRET_INVALID;
          goto cleanup;
        }
        uint64_t cur = 0;
        status = vm_atomic_cas(vm, a, w, rhs, c, &cur);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        x = cur;
        break;
      }
      case AIR_X64_ATOMIC_EXCHANGE: {
        unsigned w = (unsigned)v->aux;
        status = vm_atomic_exchange(vm, a, w, rhs, &x);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        break;
      }
      case AIR_X64_ATOMIC_LOAD:
        status = vm_atomic_load(vm, a, (unsigned)v->aux, &x);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        break;
      case AIR_X64_PAUSE:
        atomic_signal_fence(memory_order_seq_cst);
        break;
      case AIR_BITOP: {
        unsigned op = ((unsigned)v->aux >> 1) & 3u;
        int64_t bit = (int64_t)rhs;
        int64_t byte_off = bit >> 3;
        unsigned bit_idx = (unsigned)(bit & 7);
        uint64_t target = (uint64_t)((int64_t)a + byte_off);
        unsigned mask = 1u << bit_idx;
        /* Byte atomics are always naturally aligned, so a byte-wide fetch
         * operation is atomic regardless of the live thread count. */
        if (!range_ok(vm->mem_size, target, 1u)) {
          status = AIR_INTERPRET_MEMORY_BOUNDS;
          goto cleanup;
        }
        uint8_t *bp = vm->mem_base + (size_t)target;
        uint8_t old_byte = 0;
#if defined(__GNUC__) || defined(__clang__)
        if (op == 1) old_byte = __atomic_fetch_or(bp, (uint8_t)mask, __ATOMIC_SEQ_CST);
        else if (op == 2) old_byte = __atomic_fetch_and(bp, (uint8_t)~mask, __ATOMIC_SEQ_CST);
        else if (op == 3) old_byte = __atomic_fetch_xor(bp, (uint8_t)mask, __ATOMIC_SEQ_CST);
        else old_byte = __atomic_load_n(bp, __ATOMIC_SEQ_CST);
#else
        old_byte = *bp;
        if (op == 1) *bp |= (uint8_t)mask;
        else if (op == 2) *bp &= (uint8_t)~mask;
        else if (op == 3) *bp ^= (uint8_t)mask;
#endif
        x = (old_byte & mask) ? 1u : 0u;
        break;
      }
      case AIR_ZERO: case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
        air_fold_un(v->op, v->aux, a, &x);
        break;
      case AIR_UMULHI:
        x = vm_umulhi(a, rhs);
        break;
      case AIR_SDIV: case AIR_SMOD:
        if (!rhs) { status = AIR_INTERPRET_DIV_BY_ZERO; goto cleanup; }
        x = air_scalar_signed_divrem(v->op, a, rhs);
        break;
      case AIR_UDIV:
        if (!rhs) { status = AIR_INTERPRET_DIV_BY_ZERO; goto cleanup; }
        x = a / rhs;
        break;
      case AIR_UMOD:
        if (!rhs) { status = AIR_INTERPRET_DIV_BY_ZERO; goto cleanup; }
        x = a % rhs;
        break;
      case AIR_WORD_BUILTIN: {
        AirWordBuiltinKind kind=air_word_builtin_kind(v->aux);
        unsigned w=air_word_builtin_bytes(v->aux);
        if(kind==AIR_WORD_OP_ROR)x=air_word_builtin_ror(a,v->aux);
        else if(kind==AIR_WORD_OP_CTZ)x=vm_ctz64(a,w);
        else if(kind==AIR_WORD_OP_BSR)x=vm_bsr(a,w*8u);
        else {status=AIR_INTERPRET_UNSUPPORTED;goto cleanup;}
        break;
      }
      case AIR_X64_CRC32:
        x = vm_crc32c(a, rhs, (unsigned)(v->aux > 0 ? v->aux : 8));
        break;
      case AIR_X64_BMI:
        x = vm_eval_bmi((unsigned)v->aux, a, rhs);
        break;
      case AIR_ICMP:
        x = vm_eval_icmp((AirCc)v->aux, a, rhs);
        break;
      case AIR_SELECT:
        x = a ? rhs : c;
        break;
      case AIR_FADD:
        x = (v->type == AIR_F32) ? f32_to_bits(bits_to_f32(a) + bits_to_f32(rhs))
                                 : f64_to_bits(bits_to_f64(a) + bits_to_f64(rhs));
        break;
      case AIR_FSUB:
        x = (v->type == AIR_F32) ? f32_to_bits(bits_to_f32(a) - bits_to_f32(rhs))
                                 : f64_to_bits(bits_to_f64(a) - bits_to_f64(rhs));
        break;
      case AIR_FMUL:
        x = (v->type == AIR_F32) ? f32_to_bits(bits_to_f32(a) * bits_to_f32(rhs))
                                 : f64_to_bits(bits_to_f64(a) * bits_to_f64(rhs));
        break;
      case AIR_FDIV:
        x = (v->type == AIR_F32) ? f32_to_bits(bits_to_f32(a) / bits_to_f32(rhs))
                                 : f64_to_bits(bits_to_f64(a) / bits_to_f64(rhs));
        break;
      case AIR_FNEG:
        x = (v->type == AIR_F32) ? f32_to_bits(-bits_to_f32(a))
                                 : f64_to_bits(-bits_to_f64(a));
        break;
      case AIR_FABS:
        x = (v->type == AIR_F32) ? f32_to_bits(fabsf(bits_to_f32(a)))
                                 : f64_to_bits(fabs(bits_to_f64(a)));
        break;
      case AIR_FSQRT:
        x = (v->type == AIR_F32) ? f32_to_bits(sqrtf(bits_to_f32(a)))
                                 : f64_to_bits(sqrt(bits_to_f64(a)));
        break;
      case AIR_FCMP:
        x = (f->v[v->a].type == AIR_F32)
            ? (uint64_t)vm_eval_fcmp_f32((AirCc)v->aux, bits_to_f32(a), bits_to_f32(rhs))
            : (uint64_t)vm_eval_fcmp_f64((AirCc)v->aux, bits_to_f64(a), bits_to_f64(rhs));
        break;
      case AIR_I2F:
        x = (v->type == AIR_F32) ? f32_to_bits((float)(int64_t)a)
                                 : f64_to_bits((double)(int64_t)a);
        break;
      case AIR_U2F:
        x = (v->type == AIR_F32) ? f32_to_bits((float)a)
                                 : f64_to_bits((double)a);
        break;
      case AIR_F2I:
        x = f64_to_i64_sat(f->v[v->a].type == AIR_F32 ? (double)bits_to_f32(a) : bits_to_f64(a));
        break;
      case AIR_F2U:
        x = f64_to_u64_sat(f->v[v->a].type == AIR_F32 ? (double)bits_to_f32(a) : bits_to_f64(a));
        break;
      case AIR_FCONVERT:
        x = (v->type == AIR_F64) ? f64_to_bits((double)bits_to_f32(a))
                                 : f32_to_bits((float)bits_to_f64(a));
        break;
      case AIR_BITCAST_I2F:
      case AIR_BITCAST_F2I:
        x = (v->type == AIR_F32) ? mask_width(a, 4u) : a;
        break;
      case AIR_WASM_TRY:
        fr->next_val = i + 1u;
        fr->call_dst = i - b->start;
        status = air_vm_setjmp(vm, a, &x);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        fr->is_try_frame = 1;
        fr->try_pad_addr = a;
        break;
      case AIR_WASM_LONGJMP:
        status = air_vm_longjmp(vm, a, 1u);
        if (status == AIR_INTERPRET_UNWIND) {
          status = apply_unwind(vm);
          if (status != AIR_INTERPRET_OK) goto cleanup;
          called = 1;
          break;
        }
        goto cleanup;
      case AIR_CALL: {
        if (v->aux >= f->ncalls) { status = AIR_INTERPRET_INVALID; goto cleanup; }
        const AirCall *call = &f->calls[v->aux];
        if (call->x64_tls_gd) {
          /* Modeled ELF TLS general-dynamic call: resolve the TLS symbol to
           * fs_base + mapped offset instead of calling __tls_get_addr. */
          uint64_t tls_addr = 0;
          if (!air_vm_tls_addr(vm, (unsigned)call->tls_gd_data_idx, &tls_addr)) {
            vm_diag(vm, "AIR_CALL TLS GD: %s", !vm->seg_base_fs
                        ? "no guest FS segment base"
                        : "TLS symbol index is not mapped");
            status = AIR_INTERPRET_UNSUPPORTED;
            goto cleanup;
          }
          x = tls_addr;
          break;
        }
        if (call->has_vargc_val &&
            (call->vargc_val < b->start || call->vargc_val >= b->end)) {
          /* The hidden vararg count is an ordinary value; AL/AH are not
           * modeled, but the value itself stays readable. */
          status = AIR_INTERPRET_INVALID;
          goto cleanup;
        }
        unsigned callee_idx = 0;
        if (call->is_short) {
          if (call->short_data_idx < 0) { status = AIR_INTERPRET_INVALID; goto cleanup; }
          callee_idx = (unsigned)call->short_data_idx;
        } else {
          status = vm_resolve_callee(vm, a, &callee_idx);
          if (status != AIR_INTERPRET_OK) goto cleanup;
        }
        if (callee_idx >= vm->nfuncs) { status = AIR_INTERPRET_INVALID; goto cleanup; }
        AirVmFuncEntry *ce = &vm->func_table[callee_idx];
        if (ce->import_idx == AIR_VM_IMPORT_NONE && !ce->fn)
          { status = AIR_INTERPRET_INVALID; goto cleanup; }
        unsigned declared = ce->fn ? ce->fn->argc : ce->argc;
        if (!ce->is_vararg && call->nargs != declared)
          { status = AIR_INTERPRET_INVALID; goto cleanup; }
        if (ce->is_vararg && call->nargs < declared)
          { status = AIR_INTERPRET_INVALID; goto cleanup; }
        if (call->arg_start > f->ncall_args ||
            call->nargs > f->ncall_args - call->arg_start)
          { status = AIR_INTERPRET_INVALID; goto cleanup; }

        /* Most calls have a handful of arguments; keep them on the host stack
         * instead of a calloc/free pair on every interpreted call. A call
         * with a register aggregate result prepends the result home for
         * JIT/import callees, matching a SysV hidden sret pointer. */
        uint64_t sret_home = call->sysv_ret_abi
            ? fr->frame_base + (uint64_t)(int64_t)call->sysv_ret_offset : 0;
        size_t sret_slots = sret_home ? 1u : 0u;
        size_t ncall = call->nargs + sret_slots;
        enum { INLINE_CALL_ARGS = 16 };
        uint64_t inline_args[INLINE_CALL_ARGS];
        uint64_t *heap_args = ncall > INLINE_CALL_ARGS
                            ? calloc(ncall, sizeof *heap_args) : NULL;
        if (ncall > INLINE_CALL_ARGS && !heap_args) {
          status = AIR_INTERPRET_NO_MEMORY;
          goto cleanup;
        }
        uint64_t *call_args = heap_args ? heap_args : inline_args;
        if (sret_slots) {
          call_args[0] = sret_home;
        }
        for (unsigned j = 0; j < call->nargs; ++j) {
          const AirCallArg *ca = &f->call_args[call->arg_start + j];
          if (ca->val < b->start || ca->val >= b->end) {
            free(heap_args);
            status = AIR_INTERPRET_INVALID;
            goto cleanup;
          }
          call_args[j + sret_slots] = scratch[ca->val - bstart];
        }

        fr->next_val = i + 1u;
        fr->call_dst = i - b->start;

        vm_bump_exec(ce);
        if (ce->import_idx != AIR_VM_IMPORT_NONE) {
          status = air_vm_call_import(vm, (unsigned)ce->import_idx,
                                      call_args, ncall, &x);
          free(heap_args);
          if (status == AIR_INTERPRET_UNWIND || vm->unwinding) {
            status = apply_unwind(vm);
            if (status != AIR_INTERPRET_OK) goto cleanup;
            called = 1;
            break;
          }
          if (status != AIR_INTERPRET_OK) goto cleanup;
          if (sret_home) x = sret_home;
          break;
        }
        if (jit_possible && maybe_try_jit(vm, callee_idx)) {
          ++vm->last_jit_hits;
          status = vm_entry_load(ce)(vm, call_args, ncall, &x);
          free(heap_args);
          if (status == AIR_INTERPRET_UNWIND || vm->unwinding) {
            status = apply_unwind(vm);
            if (status != AIR_INTERPRET_OK) goto cleanup;
            called = 1;
            break;
          }
          if (status != AIR_INTERPRET_OK) goto cleanup;
          if (sret_home) x = sret_home;
          break;
        }

        ++vm->last_interp_calls;
        if (vm->depth >= vm->max_depth) {
          free(heap_args);
          status = AIR_INTERPRET_CALL_DEPTH;
          goto cleanup;
        }
        uint64_t block_bytes = 0;
        status = vm_prepare_call_block(vm,
                                       call->nargs ? &f->call_args[call->arg_start] : NULL,
                                       call_args + sret_slots, call->nargs,
                                       ce->uses_va_start,
                                       &block_bytes, NULL);
        if (status != AIR_INTERPRET_OK) {
          free(heap_args);
          goto cleanup;
        }
        uint64_t saved_sp = vm->guest_sp + block_bytes;
        if (!vm_frame_init(vm, &frames[vm->depth], callee_idx,
                           call_args + sret_slots, call->nargs,
                           call->nargs ? &f->call_args[call->arg_start] : NULL, sret_home, block_bytes)) {
          vm->guest_sp = saved_sp;
          free(heap_args);
          status = AIR_INTERPRET_NO_MEMORY;
          goto cleanup;
        }
        free(heap_args);
        ++vm->depth;
        called = 1;
        break;
      }
      case AIR_WASM_AOT_YIELD: {
        /* Bounded coroutine model: a registered __aiwn_yield host import owns
         * the park/wake decision; otherwise yield the host thread when available
         * and resume with the next-task operand. The SSA value is unused by the
         * HolyC lowering (AiwnWasmYield returns U0). */
        int yield_import = air_vm_find_import(vm, "__aiwn_yield");
        if (yield_import >= 0) {
          uint64_t yield_args[2] = {a, rhs};
          status = air_vm_call_import(vm, (unsigned)yield_import,
                                      yield_args, 2, &x);
          if (status != AIR_INTERPRET_OK) goto cleanup;
        } else {
          vm_thread_yield();
          x = rhs;
        }
        break;
      }
      case AIR_LADDR:
        x = (uint64_t)(unsigned)v->aux;
        break;
      case AIR_DATA_ADDR:
      case AIR_SHORT_ADDR: {
        uint64_t base = 0;
        x = air_vm_data_base(vm, (unsigned)v->aux, &base) ? base + v->imm : v->imm;
        break;
      }
      case AIR_X64_ABS_ADDR32: {
        /* Absolute ELF symbol address: only meaningful when the embedder has
         * mapped the symbol to guest memory (same index space as data). */
        uint64_t base = 0;
        if (!air_vm_data_base(vm, (unsigned)v->aux, &base)) {
          vm_diag(vm, "AIR_X64_ABS_ADDR32: symbol %d is not mapped to guest memory",
                  (int)v->aux);
          status = AIR_INTERPRET_UNSUPPORTED;
          goto cleanup;
        }
        uint32_t relocated = (uint32_t)(base + v->imm);
        x = v->type == AIR_I64 ? sign_extend(relocated, 4u) : (uint64_t)relocated;
        break;
      }
      case AIR_RAW_ASM: {
        if (!f->asms || v->aux >= f->nasms) { status = AIR_INTERPRET_INVALID; goto cleanup; }
        const AirRawAsm *ra = &f->asms[v->aux];
        switch (ra->x64_fragment) {
        case AIR_X64_FRAGMENT_THREAD_FENCE:
          atomic_thread_fence(memory_order_seq_cst);
          break;
        case AIR_X64_FRAGMENT_SIGNAL_FENCE:
          atomic_signal_fence(memory_order_seq_cst);
          break;
        case AIR_X64_FRAGMENT_ELF_LABEL:
          break; /* Pure relocation marker: no instruction, no state. */
        default:
          /* GNU setjmp/longjmp receivers and authored raw bytes need a real
           * host context; the VM never executes arbitrary host code. */
          vm_diag(vm, "AIR_RAW_ASM: %s is not executable in the portable VM "
                      "(aux=%u, %u raw bytes)",
                  ra->x64_fragment == AIR_X64_FRAGMENT_NONE
                      ? "authored host machine code" : "this native fragment",
                  (unsigned)v->aux, ra->len);
          status = AIR_INTERPRET_UNSUPPORTED;
          goto cleanup;
        }
        break;
      }
      case AIR_ADD: case AIR_SUB: case AIR_MUL:
      case AIR_AND: case AIR_OR: case AIR_XOR:
      case AIR_SHL: case AIR_SHR: case AIR_SAR:
        x = air_fold_bin(v->op, a, rhs);
        break;
      default:
        vm_diag(vm, "unsupported AIR opcode %s", air_opcode_name(v->op));
        status = AIR_INTERPRET_UNSUPPORTED;
        goto cleanup;
      }

      if (called) break;
      scratch[i - bstart] = x;
      /* No per-value next_val store: AIR_CALL, AIR_WASM_TRY and every block
       * exit publish the resume point before control can leave this loop. */
    }

    if (called) continue;

    status = vm_consume_fuel(vm, bounded);
    if (status != AIR_INTERPRET_OK) goto cleanup;

    if ((b->exit == AIR_RET || b->exit == AIR_JNZ || b->exit == AIR_JMPI ||
         b->exit == AIR_SWITCH) &&
        (b->result < b->start || b->result >= b->end || b->result >= f->nv)) {
      status = AIR_INTERPRET_INVALID;
      goto cleanup;
    }

    switch (b->exit) {
    case AIR_RET: {
      uint64_t ret_val = scratch[b->result - bstart];
      if (f->sysv_ret_abi) {
        if (!fr->sret_dst) { status = AIR_INTERPRET_INVALID; goto cleanup; }
        status = vm_copy_sret(vm, (unsigned)f->sysv_ret_abi, ret_val, fr->sret_dst);
        if (status != AIR_INTERPRET_OK) goto cleanup;
        ret_val = fr->sret_dst;
      }
      vm->guest_sp = fr->entry_sp + fr->outgoing_stack;
      frame_clear(fr);
      --vm->depth;
      if (vm->depth == base_depth) {
        *result = ret_val;
        if (fuel_used && bounded) *fuel_used = fuel - vm->fuel_remaining;
        return AIR_INTERPRET_OK;
      }
      AirVmFrame *caller = &frames[vm->depth - 1u];
      caller->scratch[caller->call_dst] = ret_val;
      break;
    }
    case AIR_TRAP:
      status = AIR_INTERPRET_TRAP;
      goto cleanup;
    case AIR_JNZ: {
      unsigned ft = air_jnz_false(b, fr->block_idx);
      if (b->target >= f->nb || ft >= f->nb) { status = AIR_INTERPRET_INVALID; goto cleanup; }
      fr->block_idx = scratch[b->result - bstart] ? b->target : ft;
      fr->next_val = f->block[fr->block_idx].start;
      break;
    }
    case AIR_JMP:
      if (b->target >= f->nb) { status = AIR_INTERPRET_INVALID; goto cleanup; }
      fr->block_idx = b->target;
      fr->next_val = f->block[fr->block_idx].start;
      break;
    case AIR_JMPI: {
      uint64_t tgt = scratch[b->result - bstart];
      if (tgt >= f->nb) { status = AIR_INTERPRET_INVALID; goto cleanup; }
      fr->block_idx = (unsigned)tgt;
      fr->next_val = f->block[fr->block_idx].start;
      break;
    }
    case AIR_SWITCH: {
      if (b->target >= f->nswitches) { status = AIR_INTERPRET_INVALID; goto cleanup; }
      const AirSwitch *sw = &f->switches[b->target];
      int64_t key = (int64_t)scratch[b->result - bstart];
      unsigned dst = sw->default_block;
      for (unsigned ci = 0; ci < sw->count; ++ci) {
        if (sw->start + ci >= f->nswitch_cases) { status = AIR_INTERPRET_INVALID; goto cleanup; }
        const AirSwitchCase *sc = &f->switch_cases[sw->start + ci];
        int64_t lo = (int64_t)sc->key;
        uint64_t dist = (uint64_t)key - (uint64_t)lo;
        if (key >= lo && dist <= sc->span) {
          dst = sc->block;
          break;
        }
      }
      if (dst >= f->nb) { status = AIR_INTERPRET_INVALID; goto cleanup; }
      fr->block_idx = dst;
      fr->next_val = f->block[fr->block_idx].start;
      break;
    }
    case AIR_NEXT:
      ++fr->block_idx;
      if (fr->block_idx >= f->nb) { status = AIR_INTERPRET_INVALID; goto cleanup; }
      fr->next_val = f->block[fr->block_idx].start;
      break;
    default:
      status = AIR_INTERPRET_UNSUPPORTED;
      goto cleanup;
    }
  }

cleanup:
  while (vm->depth > base_depth) {
    --vm->depth;
    vm->guest_sp = frames[vm->depth].entry_sp + frames[vm->depth].outgoing_stack;
    frame_clear(&frames[vm->depth]);
  }
  return status;
}
