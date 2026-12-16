/* Exercise actual emitted AIR, not an assembly approximation. The timed
 * loop is guest code inside one native entry. Build twice with identical
 * flags except for AIR_E2K_LINK_BYPASS; do not mix objects or guest code. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "air/air.h"
#include "air/e2k.h"
#include "../../src/e2k_bridge.h"
#include "../../src/e2k_thunk.h"

#undef NDEBUG
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define ARG(n) {.op=AIR_ARG,.imm=(n)}
#define IMM(n) {.op=AIR_IMM,.imm=(uintptr_t)(n)}
#define BIN(op_,x,y) {.op=AIR_##op_,.a=(x),.b=(y)}
#define CALL(fn,site) {.op=AIR_CALL,.a=(fn),.aux=(site)}
#define GET(n) {.op=AIR_VGET,.imm=(n)}
#define SET(n,val) {.op=AIR_VSET,.imm=(n),.a=(val)}
#define RET(first,last,id) {.start=(first),.end=(last),.result=(id),.exit=AIR_RET}
#define SEED UINT64_C(0xb7235ca97b959be5)
#define MASK UINT64_C(0x3562b2e720cc8709)

enum { PAGE = 4096, CODE = 16*PAGE, STACK = 1 << 19, MAX_LIVE = 120, SAMPLES = 9 };
typedef struct {
  uint8_t *base, *walk, *driver;
  AirE2kStats stats, loop;
  unsigned live, ffi;
} Kernel;

extern uint64_t rb_ticks(uint64_t);
static _Alignas(16) uint8_t stack[STACK];
static const Kernel *check_frames;
static unsigned depth, callbacks, checks;
static uintptr_t root_fp;

/* At the bottom of the native variant the call chain must be visible to
 * a conventional software walker, including the outermost arbitrary FP. */
static uint64_t native_leaf(uint64_t x) {
  ++callbacks;
  const Kernel *k = check_frames;
  if (k) {
    AirE2kEntry *e = air_e2k_thread()->active;
    assert(e && !e->parent && e->stack_hi == (uintptr_t)(stack + STACK));
    assert(e->sp >= (uintptr_t)stack && e->sp < e->stack_hi);
    uint64_t fp = e->fp;
    for (unsigned i = 0; i <= depth + 1; ++i) {
      uint64_t pc = air_e2k_caller(e, i, e->sp, e->stack_hi);
      uintptr_t entry = (uintptr_t)(i <= depth ? k->walk : k->driver);
      size_t len = i <= depth ? k->stats.code_bytes : k->loop.code_bytes;
      assert(pc >= entry && pc-entry < len);
      assert(fp >= e->sp && fp <= e->stack_hi - sizeof(AirE2kFrame) && !(fp & 15));
      AirE2kFrame f;
      memcpy(&f, (void *)(uintptr_t)fp, sizeof(f));
      if (i == depth + 1)
        assert(f.return_pc == e->leave && f.caller_fp == root_fp);
      else
        assert(f.caller_fp > fp);
      fp = f.caller_fp;
    }
    assert(!air_e2k_caller(e, depth+2, e->sp, e->stack_hi));
  }
  return x ^ MASK;
}

static void emit(uint8_t *entry, size_t capacity, AirFunction *f) {
  AirMachineCode mc = {0};
  AirCompileError error = {0};
  assert(!((uintptr_t)entry & (PAGE-1)));
  if (!air_compile_detailed(AIR_TARGET_E2K, f, &mc, NULL, &error)) {
    fprintf(stderr, "e2k compilation failed: %s (%u)\n", error.message, error.line);
    exit(1);
  }
  assert(mc.size && mc.size <= capacity);
  memcpy(entry, mc.bytes, mc.size);
  air_machine_code_dispose(&mc);
}

static Kernel build(unsigned live, unsigned ffi) {
  assert(live <= MAX_LIVE);
  Kernel k = {.live=live,.ffi=ffi};
  k.base = mmap(NULL, CODE, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  assert(k.base != MAP_FAILED);
  k.driver = k.base + PAGE;
  k.walk = k.base + 2*PAGE;

  uint8_t params[3] = {0};
  if (ffi) {
    assert(air_e2k_thunk(k.base, PAGE, (uintptr_t)air_e2k_native_thunk,
                        (uintptr_t)native_leaf, 1, 0));
  } else {
    AirValue v[] = {ARG(0), IMM(MASK), BIN(XOR,0,1)};
    AirBlock b[] = {RET(0,3,2)};
    AirFunction f = {AIR_LITERAL(v,b),.argc=1,.param_f64=params};
    emit(k.base, PAGE, &f);
  }

  /* walk(d,x): recurse with x+d. Keep 'live' independent values across
   * the call and read each twice on the way back. At d=0 use either a
   * generated leaf or the native import with exactly the same result. */
  AirValue w[4*MAX_LIVE+16] = {ARG(0), {.op=AIR_ZERO,.a=0},
                              ARG(0), ARG(1), IMM(1), BIN(SUB,2,4), BIN(ADD,2,3)};
  unsigned n = 7, lane[MAX_LIVE];
  for (unsigned i = 0; i < live; ++i) {
    w[n++] = (AirValue)IMM(i+1);
    lane[i] = n;
    w[n] = (AirValue)BIN(XOR,3,n-1);
    ++n;
  }
  w[n++] = (AirValue)IMM(k.walk);
  w[n] = (AirValue)CALL(n-1,0);
  ++n;
  for (unsigned pass = 0; pass < 2; ++pass) {
    for (unsigned i = 0; i < live; ++i) {
      w[n] = (AirValue){.op=pass ? AIR_XOR : AIR_ADD,.a=n-1,.b=lane[i]};
      ++n;
    }
  }
  unsigned leaf = n;
  w[n++] = (AirValue)ARG(1);
  w[n++] = (AirValue)IMM(k.base);
  w[n] = (AirValue)CALL(n-1,1);
  ++n;
  assert(n <= AIR_ARRAY_COUNT(w));
  AirBlock wb[] = {{.end=2,.exit=AIR_JNZ,.result=1,.target=2},
                   RET(2,leaf,leaf-1), RET(leaf,n,n-1)};
  AirFunction walk = {.v=w,.nv=n,.block=wb,.nb=3,.argc=2,.param_f64=params,
                      .calls=(AirCall[]){{.nargs=2},{.nargs=1,.arg_start=2}},.ncalls=2,
                      .call_args=(AirCallArg[]){{.val=5},{.val=6},{.val=leaf}},.ncall_args=3,
                      .e2k_stats=&k.stats};
  emit(k.walk, CODE - 2*PAGE, &walk);

  /* The driver's loop-carried dependency prevents dead calls. The call
   * target and the recursion body are identical for every iteration. */
  AirValue d[] = {ARG(0),SET(0,0),ARG(1),SET(1,2),
                  ARG(2),GET(1),IMM(k.walk),CALL(6,0),SET(1,7),
                  GET(0),IMM(1),BIN(SUB,9,10),SET(0,11), GET(1)};
  AirBlock db[] = {{.end=4,.exit=AIR_NEXT},
                   {.start=4,.end=13,.exit=AIR_JNZ,.result=11,.target=1},RET(13,14,13)};
  AirFunction driver = {AIR_LITERAL(d,db),.argc=3,.param_f64=params,
                        .vars=(AirVar[]){{.type=AIR_I64},{.type=AIR_I64}},.nvars=2,
                        .calls=(AirCall[]){{.nargs=2}},.ncalls=1,
                        .call_args=(AirCallArg[]){{.val=4},{.val=5}},.ncall_args=2,
                        .e2k_stats=&k.loop};
  emit(k.driver, PAGE, &driver);
  assert(!mprotect(k.base, CODE, PROT_READ|PROT_EXEC));
  __builtin___clear_cache((char *)k.base, (char *)k.base + CODE);
  return k;
}

static uint64_t reference(unsigned live, unsigned d, uint64_t x) {
  if (!d) return x ^ MASK;
  uint64_t value = reference(live,d-1,x+d);
  for (unsigned i = 1; i <= live; ++i) value += x ^ i;
  for (unsigned i = 1; i <= live; ++i) value ^= x ^ i;
  return value;
}

static uint64_t invoke(const Kernel *k, unsigned d, unsigned count, int timed) {
  assert(count && (uint64_t)(d+1)*k->stats.frame_bytes + k->loop.frame_bytes < STACK-256);
  AirE2kEntry e;
  AirE2kThread *t = air_e2k_thread();
  depth = d;
  callbacks = 0;
  check_frames = timed ? NULL : k;
  /* Misinterpreting this aligned, deliberately unreadable profiling FP
   * as a software frame would fault even though the entry is valid. */
  root_fp = count & 1 ? 16 : 0;
  memset(stack, 0xa5, 64);
  int64_t args[] = {count, (int64_t)SEED, d};
  assert(air_e2k_entry_begin(&e, t, (uintptr_t)k->driver, (uintptr_t)(stack+STACK),
                             root_fp, (uintptr_t)air_e2k_guest_leave, 3, args));
  uint64_t start = timed ? rb_ticks(count) : 0;
  uint64_t got = air_e2k_gateway(&e);
  uint64_t ticks = timed ? rb_ticks(got) - start : 0;
  assert(air_e2k_entry_end(&e) == AIR_E2K_ENTRY_DONE && !t->active && !t->pending.pc);
  assert(callbacks == k->ffi * count);
  for (unsigned i = 0; i < 64; ++i) assert(stack[i] == 0xa5);
  uint64_t expected = SEED;
  for (unsigned i = 0; i < count; ++i) expected = reference(k->live,d,expected);
  if (got != expected) {
    fprintf(stderr, "ffi=%u live=%u depth=%u n=%u got=%016" PRIx64 " expected=%016" PRIx64 "\n",
            k->ffi, k->live, d, count, got, expected);
    exit(1);
  }
  ++checks;
  return ticks;
}

static void measure(const Kernel *k, unsigned d) {
  uint64_t dt[SAMPLES];
  unsigned n = k->live >= 64 ? 64 : 256;
  invoke(k,d,32,1);
  for (unsigned i = 0; i < SAMPLES; ++i) {
    uint64_t a = invoke(k,d,n,1), b = invoke(k,d,n*2,1);
    if (b <= a) {
      a = invoke(k,d,n,1);
      b = invoke(k,d,n*2,1);
      if (b <= a) {
        fprintf(stderr, "cannot obtain positive CLKR slope, pin one CPU\n");
        exit(1);
      }
    }
    unsigned j = i;
    while (j && b-a < dt[j-1]) { dt[j] = dt[j-1]; --j; }
    dt[j] = b-a;
  }
  const AirE2kStats *s = &k->stats;
  printf("%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%.3f,%.3f,%.3f\n",
         AIR_E2K_LINK_BYPASS,k->ffi,k->live,d,s->code_bytes,s->packet_count,
         s->alu_slots,s->nop_cycles,s->frame_bytes,s->window_gprs,
         s->spills.stores,s->spills.loads,s->caller_saves.stores,s->caller_saves.loads,
         s->memory.stores,s->memory.loads,dt[1]/(double)n,dt[SAMPLES/2]/(double)n,
         dt[SAMPLES-2]/(double)n);
}

int main(int argc, char **argv) {
  int timing = argc == 2 && !strcmp(argv[1],"--measure");
  if (argc > 1 && !timing) {
    fprintf(stderr, "usage: %s [--measure]\n", argv[0]);
    return 2;
  }
  static const unsigned live[] = {0,4,16,80,82,84,120};
  static const unsigned depths[] = {0,1,4,16,32};
  if (timing)
    puts("bypass,ffi,live,depth,bytes,packets,slots,nops,frame,window,spill,reload,"
         "save,restore,stores,loads,low_cycles,median_cycles,high_cycles");
  for (unsigned i = 0; i < AIR_ARRAY_COUNT(live); ++i) {
    for (unsigned ffi = 0; ffi <= 1; ++ffi) {
      Kernel k = build(live[i],ffi);
      for (unsigned j = 0; j < AIR_ARRAY_COUNT(depths); ++j) {
        unsigned d = depths[j];
        invoke(&k,d,1,0);
        invoke(&k,d,4,0);
        if (timing) measure(&k,d);
      }
      assert(!munmap(k.base, CODE));
    }
  }
  fprintf(stderr,"JIT linkage: bypass=%d, %u checked executions passed\n",
          AIR_E2K_LINK_BYPASS,checks);
  return 0;
}
