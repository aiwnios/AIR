/* AIRBC Profile 4 VM coverage: memory, atomics, posit kernels, structured
 * try/longjmp, host FFI and the JIT tiering hook.
 *
 * Every case drives the public AirBcVm API in include/air/bc_vm.h
 * with AIR functions built from libair, so it exercises the same interpreter
 * that `airc vm-run` uses.  `--emit-bundle PATH` additionally writes a
 * profile-3 AirScalarBundle for the CLI smoke test (test_airc_vm_run.py). */
#undef NDEBUG
#include "air/air.h"
#include "air/atomic_rmw.h"
#include "air/bc_vm.h"
#include "air/bytecode.h"
#include "air/interpret.h"
#include "air/sort.h"
#include "air/text.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
#include <sys/mman.h>
#endif
#if defined(__linux__)
#include <pthread.h>
#include <unistd.h>
#endif

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
      abort();                                                                 \
    }                                                                          \
  } while (0)

#define LIT(vals, blocks) { .v = (vals), .nv = AIR_ARRAY_COUNT(vals), \
                            .block = (blocks), .nb = AIR_ARRAY_COUNT(blocks) }

static AirBcVm *new_vm(AirVmConfig *cfg) {
  AirInterpretStatus err = AIR_INTERPRET_INVALID;
  AirBcVm *vm = air_vm_create(cfg, &err);
  assert(vm && err == AIR_INTERPRET_OK);
  return vm;
}

static unsigned add_fn(AirBcVm *vm, const AirFunction *fn, const char *name) {
  unsigned idx = 0;
  assert(air_vm_add_function(vm, fn, name, NULL, AIR_U64, &idx) == AIR_INTERPRET_OK);
  return idx;
}

/* Ordered compares with VGET on either side, compared against an otherwise
 * identical block with an independent IMM between the VGET and ICMP. */
static void test_vget_icmp_fusion(void) {
  static const uint64_t words[] = {0, 1, INT64_MAX, UINT64_C(1) << 63, UINT64_MAX};
  for (unsigned rev = 0; rev < 2; ++rev) {
    for (unsigned signed_cc = 0; signed_cc < 2; ++signed_cc) {
      const AirCc cc = signed_cc ? AIR_CC_SLT : AIR_CC_ULT;
      AirValue v[] = {
        {.op=AIR_ARG, .type=AIR_U64, .imm=0},
        {.op=AIR_ARG, .type=AIR_U64, .imm=1},
        {.op=AIR_VSET, .type=AIR_U64, .a=0, .imm=0},
        {.op=AIR_VGET, .type=AIR_U64, .imm=0},
        {.op=AIR_ICMP, .type=AIR_BOOL, .a=rev?1:3, .b=rev?3:1, .aux=cc},
        {.op=AIR_IMM, .type=AIR_U64, .imm=2},
        {.op=AIR_MUL, .type=AIR_U64, .a=3, .b=5},
        {.op=AIR_OR, .type=AIR_U64, .a=6, .b=4},
      };
      AirValue plain[AIR_ARRAY_COUNT(v)];
      memcpy(plain, v, sizeof(v));
      plain[4] = v[5]; plain[5] = v[4];
      plain[6].b = 4; plain[7].b = 5;
      AirBlock b[] = {{.start=0, .end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=7}};
      AirFunction fn = LIT(v, b), control = LIT(plain, b);
      fn.argc = control.argc = 2;
      fn.nvars = control.nvars = 1;
      AirBcVm *vm = new_vm(NULL);
      unsigned fused = add_fn(vm, &fn, "fused-cmp");
      unsigned unfused = add_fn(vm, &control, "unfused-cmp");
      for (unsigned a = 0; a < AIR_ARRAY_COUNT(words); ++a) {
        for (unsigned c = 0; c < AIR_ARRAY_COUNT(words); ++c) {
          const uint64_t args[] = {words[a], words[c]};
          const uint64_t lhs = args[rev], rhs = args[!rev];
          const uint64_t sign = signed_cc ? UINT64_C(1) << 63 : 0;
          const uint64_t expected = (2 * args[0]) | ((lhs ^ sign) < (rhs ^ sign));
          for (uint64_t fuel = 0; fuel <= AIR_ARRAY_COUNT(v) + 1u; ++fuel) {
            uint64_t got = 0, oracle = 0, used = 0, oracle_used = 0;
            const AirInterpretStatus fst = air_vm_exec(vm, fused, args, 2, fuel, &got, &used);
            const AirInterpretStatus ust = air_vm_exec(vm, unfused, args, 2, fuel, &oracle, &oracle_used);
            const bool enough = !fuel || fuel > AIR_ARRAY_COUNT(v);
            CHECK(fst == ust);
            CHECK(fst == (enough ? AIR_INTERPRET_OK : AIR_INTERPRET_FUEL_EXHAUSTED));
            if (enough) {
              CHECK(got == oracle && got == expected);
              CHECK(!fuel || (used == AIR_ARRAY_COUNT(v) + 1u && used == oracle_used));
            }
          }
        }
      }
      air_vm_free(vm);
    }
  }
}

/* ---- memory ---------------------------------------------------------- */

static void test_memory(void) {
  AirBcVm *vm = new_vm(NULL);
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_IMM, .type=AIR_U64, .imm=UINT64_C(0x1122334455667788)},
    {.op=AIR_STORE, .type=AIR_U64, .a=0, .b=1, .aux=8},
    {.op=AIR_LOAD, .type=AIR_U64, .a=0, .aux=8},
    {.op=AIR_IMM, .type=AIR_U64, .imm=8},
    {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=4},
    {.op=AIR_LOAD, .type=AIR_U64, .a=5, .aux=8},
    {.op=AIR_XOR, .type=AIR_U64, .a=3, .b=6},
  };
  AirBlock b[] = {{.start=0, .end=8, .exit=AIR_RET, .result=7}};
  AirFunction fn = LIT(v, b);
  fn.argc = 1;
  unsigned idx = add_fn(vm, &fn, "mem");
  uint64_t addr = 0;
  assert(air_vm_alloc(vm, 64, 16, &addr) == AIR_INTERPRET_OK);
  assert(addr >= 16 && addr % 16 == 0);
  uint64_t out = 0;
  assert(air_vm_exec(vm, idx, &addr, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == UINT64_C(0x1122334455667788)); /* stored word XOR zeroed neighbor */
  uint64_t stored = 0;
  assert(air_vm_read(vm, addr, &stored, 8) == AIR_INTERPRET_OK);
  assert(stored == UINT64_C(0x1122334455667788));
  /* Out-of-bounds access must be reported, not wrapped. */
  uint64_t edge = (uint64_t)vm->mem_size - 4;
  assert(air_vm_exec(vm, idx, &edge, 1, 0, &out, NULL) == AIR_INTERPRET_MEMORY_BOUNDS);
  /* Scalar helpers and byte moves round-trip through guest memory. */
  assert(air_vm_store_scalar(vm, addr + 8, 4, 0, UINT64_C(0xdeadbeef)) == AIR_INTERPRET_OK);
  uint64_t word = 0;
  assert(air_vm_load_scalar(vm, addr + 8, 4, 0, 0, &word) == AIR_INTERPRET_OK);
  assert(word == UINT64_C(0xdeadbeef));
  assert(air_vm_memset(vm, addr + 16, 0x5a, 8) == AIR_INTERPRET_OK);
  assert(air_vm_memcpy(vm, addr + 24, addr + 16, 8) == AIR_INTERPRET_OK);
  int cmp = 1;
  assert(air_vm_memcmp(vm, addr + 16, addr + 24, 8, &cmp) == AIR_INTERPRET_OK && cmp == 0);
  /* Volatile accesses keep their fences and still move the bytes. */
  AirValue vol_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_IMM, .type=AIR_U64, .imm=0x5a},
    {.op=AIR_STORE, .type=AIR_U64, .a=0, .b=1, .aux=8 | AIR_MEM_VOLATILE},
    {.op=AIR_LOAD, .type=AIR_U64, .a=0, .aux=8 | AIR_MEM_VOLATILE},
  };
  AirBlock vol_b[] = {{.start=0, .end=4, .exit=AIR_RET, .result=3}};
  AirFunction vol = LIT(vol_v, vol_b);
  vol.argc = 1;
  unsigned vol_idx = add_fn(vm, &vol, "volatile");
  assert(air_vm_exec(vm, vol_idx, &addr, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 0x5a);
  assert(air_vm_free_mem(vm, addr) == AIR_INTERPRET_OK);
  air_vm_free(vm);
}

/* ---- atomics -------------------------------------------------------- */

static void test_atomics(void) {
  AirBcVm *vm = new_vm(NULL);
  uint64_t addr = 0;
  assert(air_vm_alloc(vm, 16, 8, &addr) == AIR_INTERPRET_OK);

  AirValue rmw_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_IMM, .type=AIR_U64, .imm=5},
    {.op=AIR_ATOMIC_RMW, .type=AIR_U64, .a=0, .b=1, .aux=8 | (AIR_RMW_ADD << 4)},
    {.op=AIR_LOAD, .type=AIR_U64, .a=0, .aux=8},
  };
  AirBlock rmw_b[] = {{.start=0, .end=4, .exit=AIR_RET, .result=2}};
  AirFunction rmw = LIT(rmw_v, rmw_b);
  rmw.argc = 1;
  unsigned rmw_idx = add_fn(vm, &rmw, "rmw");
  uint64_t out = 0;
  assert(air_vm_exec(vm, rmw_idx, &addr, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 0); /* old value of a zeroed slot */
  assert(air_vm_exec(vm, rmw_idx, &addr, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 5); /* second RMW observes the first result */
  uint64_t mem = 0;
  assert(air_vm_read(vm, addr, &mem, 8) == AIR_INTERPRET_OK && mem == 10);

  AirValue cas_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_ARG, .type=AIR_U64, .imm=2},
    {.op=AIR_ATOMIC_CAS, .type=AIR_U64, .a=0, .b=1, .c=2, .aux=8},
    {.op=AIR_LOAD, .type=AIR_U64, .a=0, .aux=8},
  };
  AirBlock cas_b[] = {{.start=0, .end=5, .exit=AIR_RET, .result=4}};
  AirFunction cas = LIT(cas_v, cas_b);
  cas.argc = 3;
  unsigned cas_idx = add_fn(vm, &cas, "cas");
  uint64_t args[3] = {addr, 10, 77};
  assert(air_vm_exec(vm, cas_idx, args, 3, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 77); /* successful exchange stores the replacement */
  args[1] = 10;      /* stale expected value: no store */
  args[2] = 99;
  assert(air_vm_exec(vm, cas_idx, args, 3, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 77);
  air_vm_free(vm);
}

/* ---- posit kernels -------------------------------------------------- */

static void test_posit(void) {
  /* es=2 encodings: 1.0=0x40.., 2.0=0x48.., 3.0=0x4c.., 1.5=0x44.., 0.5=0x38.. */
  assert(air_vm_posit32_add(0x40000000u, 0x40000000u) == 0x48000000u);
  assert(air_vm_posit32_sub(0x40000000u, 0x40000000u) == 0u);
  assert(air_vm_posit32_mul(0x44000000u, 0x48000000u) == 0x4c000000u);
  assert(air_vm_posit32_div(0x40000000u, 0x38000000u) == 0x48000000u);
  assert(air_vm_posit64_add(UINT64_C(0x4000000000000000), UINT64_C(0x4000000000000000))
         == UINT64_C(0x4800000000000000));
  assert(air_vm_posit64_sub(UINT64_C(0x4000000000000000), UINT64_C(0x4000000000000000)) == 0u);
  assert(air_vm_posit64_mul(UINT64_C(0x4400000000000000), UINT64_C(0x4800000000000000))
         == UINT64_C(0x4c00000000000000));
  assert(air_vm_posit64_div(UINT64_C(0x4000000000000000), UINT64_C(0x3800000000000000))
         == UINT64_C(0x4800000000000000));
}

/* ---- structured try / longjmp --------------------------------------- */

static void test_try_longjmp(void) {
  AirBcVm *vm = new_vm(NULL);
  uint64_t env = 0;
  assert(air_vm_alloc(vm, 8, 8, &env) == AIR_INTERPRET_OK);
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64},                              /* 0: env */
    {.op=AIR_WASM_TRY, .type=AIR_U64, .a=0},                   /* 1: 0 then 1 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=0},                      /* 2 */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=1, .b=2, .aux=AIR_CC_NE},/* 3 */
    {.op=AIR_VSET, .type=AIR_U64, .a=1, .imm=0},               /* 4 */
    {.op=AIR_ARG, .type=AIR_U64},                              /* 5: env again */
    {.op=AIR_WASM_LONGJMP, .type=AIR_U64, .a=5},               /* 6 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=99},                     /* 7 */
    {.op=AIR_NOP, .type=AIR_U64},                              /* 8 */
    {.op=AIR_VGET, .type=AIR_U64, .imm=0},                     /* 9 */
  };
  AirVar slots[] = {{.type=AIR_U64}};
  AirBlock b[] = {
    {.start=0, .end=5, .exit=AIR_JNZ, .result=3, .target=2},
    {.start=5, .end=8, .exit=AIR_RET, .result=7},
    {.start=8, .end=10, .exit=AIR_RET, .result=9},
  };
  AirFunction fn = LIT(v, b);
  fn.argc = 1;
  fn.vars = slots;
  fn.nvars = 1;
  unsigned idx = add_fn(vm, &fn, "try");
  uint64_t out = 0;
  assert(air_vm_exec(vm, idx, &env, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 1); /* longjmp(env, 0) is normalized to 1 */
  /* A longjmp to an address that was never captured is invalid. */
  uint64_t bad = env + 8;
  AirValue v2[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_WASM_LONGJMP, .type=AIR_U64, .a=0},
  };
  AirBlock b2[] = {{.start=0, .end=2, .exit=AIR_TRAP}};
  AirFunction fn2 = LIT(v2, b2);
  fn2.argc = 1;
  unsigned idx2 = add_fn(vm, &fn2, "bad");
  assert(air_vm_exec(vm, idx2, &bad, 1, 0, &out, NULL) == AIR_INTERPRET_INVALID);
  air_vm_free(vm);
}

/* ---- host FFI and JIT hook ------------------------------------------ */

typedef struct {
  unsigned import_calls;
  unsigned compiles;
  unsigned frees;
} HookCtx;

static AirInterpretStatus host_scale(AirBcVm *vm, void *ctx, const uint64_t *args,
                                     size_t argc, uint64_t *result) {
  (void)vm;
  HookCtx *hooks = ctx;
  ++hooks->import_calls;
  if (argc < 1) return AIR_INTERPRET_INVALID;
  *result = args[0] * 3u + 1u;
  return AIR_INTERPRET_OK;
}

static AirInterpretStatus compiled_entry(AirBcVm *vm, const uint64_t *args,
                                         size_t argc, uint64_t *result) {
  int import = air_vm_find_import(vm, "host_scale");
  if (import < 0) return AIR_INTERPRET_INVALID;
  return air_vm_call_import(vm, (unsigned)import, args, argc, result);
}

static AirInterpretStatus jit_compile_ok(void *ctx, const AirFunction *fn, unsigned idx,
                                         AirVmCompiledFn *entry_out, void **handle_out) {
  (void)fn; (void)idx;
  HookCtx *hooks = ctx;
  ++hooks->compiles;
  *entry_out = compiled_entry;
  *handle_out = hooks;
  return AIR_INTERPRET_OK;
}

static AirInterpretStatus jit_compile_reject(void *ctx, const AirFunction *fn, unsigned idx,
                                             AirVmCompiledFn *entry_out, void **handle_out) {
  (void)fn; (void)idx; (void)entry_out; (void)handle_out;
  ++((HookCtx *)ctx)->compiles;
  return AIR_INTERPRET_UNSUPPORTED;
}

static void jit_release(void *ctx, void *handle) {
  (void)handle;
  ++((HookCtx *)ctx)->frees;
}

static void test_ffi_and_jit(void) {
  HookCtx hooks = {0};
  AirVmConfig cfg = {.hot_threshold = 1, .mode = AIR_VM_MODE_AUTO,
                     .jit_compile = jit_compile_ok, .jit_free = jit_release,
                     .jit_ctx = &hooks};
  AirBcVm *vm = new_vm(&cfg);
  assert(air_vm_register_import(vm, "host_scale", host_scale, &hooks, NULL) == AIR_INTERPRET_OK);
  assert(air_vm_find_import(vm, "host_scale") >= 0);
  uint64_t ffi_out = 0;
  uint64_t ffi_arg = 7;
  assert(air_vm_call_import(vm, (unsigned)air_vm_find_import(vm, "host_scale"),
                            &ffi_arg, 1, &ffi_out) == AIR_INTERPRET_OK);
  assert(ffi_out == 22 && hooks.import_calls == 1);

  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},
    {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=1},
  };
  AirBlock b[] = {{.start=0, .end=3, .exit=AIR_RET, .result=2}};
  AirFunction fn = LIT(v, b);
  fn.argc = 1;
  unsigned idx = add_fn(vm, &fn, "hot");
  uint64_t out = 0;
  uint64_t arg = 7;
  /* hot_threshold=1 promotes on the first entry; the compiled entry calls
   * back into the VM's import table, so FFI and JIT are both exercised. */
  assert(air_vm_exec(vm, idx, &arg, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 22 && hooks.compiles == 1 && hooks.import_calls == 2);
  assert(vm->last_jit_hits == 1 && vm->last_interp_calls == 0);
  assert(air_vm_exec(vm, idx, &arg, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 22 && hooks.compiles == 1 && hooks.import_calls == 3);
  assert(vm->last_jit_hits == 1);
  air_vm_free(vm);
  assert(hooks.frees == 1);

  /* A rejecting compiler must leave execution in the interpreter and must
   * not retry the same function. */
  HookCtx reject = {0};
  AirVmConfig cfg2 = {.hot_threshold = 1, .mode = AIR_VM_MODE_AUTO,
                      .jit_compile = jit_compile_reject, .jit_ctx = &reject};
  AirBcVm *vm2 = new_vm(&cfg2);
  unsigned idx2 = add_fn(vm2, &fn, "cold");
  assert(air_vm_exec(vm2, idx2, &arg, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 8);
  assert(air_vm_exec(vm2, idx2, &arg, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 8);
  assert(reject.compiles == 1);
  assert(vm2->last_jit_hits == 0 && vm2->last_interp_calls == 1);
  air_vm_free(vm2);

  /* Mode INTERPRET must bypass an installed compiler entirely. */
  HookCtx off = {0};
  AirVmConfig cfg3 = {.hot_threshold = 1, .mode = AIR_VM_MODE_INTERPRET,
                      .jit_compile = jit_compile_ok, .jit_ctx = &off};
  AirBcVm *vm3 = new_vm(&cfg3);
  unsigned idx3 = add_fn(vm3, &fn, "off");
  assert(air_vm_exec(vm3, idx3, &arg, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 8 && off.compiles == 0);
  air_vm_free(vm3);
}

/* ---- fuel ----------------------------------------------------------- */

static void test_fuel(void) {
  AirBcVm *vm = new_vm(NULL);
  AirValue v[] = {
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},
    {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=0},
  };
  AirBlock b[] = {{.start=0, .end=2, .exit=AIR_RET, .result=1}};
  AirFunction fn = LIT(v, b);
  unsigned idx = add_fn(vm, &fn, "fuel");
  uint64_t out = 0, used = 0;
  assert(air_vm_exec(vm, idx, NULL, 0, 1, &out, &used) == AIR_INTERPRET_FUEL_EXHAUSTED);
  assert(air_vm_exec(vm, idx, NULL, 0, 3, &out, &used) == AIR_INTERPRET_OK);
  assert(out == 2 && used == 3);
  air_vm_free(vm);
}

/* ---- frame and stack contract --------------------------------------- */

static void test_frame_and_stack(void) {
  AirBcVm *vm = new_vm(NULL);
  AirValue addr_v[] = {{.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-8}};
  AirBlock addr_b[] = {{.start=0, .end=1, .exit=AIR_RET, .result=0}};
  AirFunction addr_fn = LIT(addr_v, addr_b);
  addr_fn.frame_size = 16;
  unsigned addr_idx = add_fn(vm, &addr_fn, "frame_addr");
  uint64_t out = 0;
  assert(air_vm_exec(vm, addr_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  /* Locals live in [-frame_size, 0) relative to the top of the frame. */
  assert(out == (uint64_t)vm->mem_size - 8u);

  AirValue stack_v[] = {
    {.op=AIR_IMM, .type=AIR_U64, .imm=64},                 /* 0 */
    {.op=AIR_STACK_ALLOC, .type=AIR_U64, .a=0, .aux=16},   /* 1 -> sp */
    {.op=AIR_STACK_SAVE, .type=AIR_U64},                   /* 2 -> mark */
    {.op=AIR_IMM, .type=AIR_U64, .imm=32},                 /* 3 */
    {.op=AIR_STACK_ALLOC, .type=AIR_U64, .a=3, .aux=8},    /* 4 -> sp2 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=7},                  /* 5 */
    {.op=AIR_STORE, .type=AIR_U64, .a=4, .b=5, .aux=8},    /* 6 */
    {.op=AIR_LOAD, .type=AIR_U64, .a=4, .aux=8},           /* 7 */
    {.op=AIR_STACK_RESTORE, .type=AIR_U64, .a=2},          /* 8 */
    {.op=AIR_STACK_SAVE, .type=AIR_U64},                   /* 9 */
    {.op=AIR_SUB, .type=AIR_U64, .a=9, .b=2},              /* 10 == 0 after restore */
    {.op=AIR_ADD, .type=AIR_U64, .a=7, .b=10},             /* 11 == 7 */
  };
  AirBlock stack_b[] = {{.start=0, .end=12, .exit=AIR_RET, .result=11}};
  AirFunction stack_fn = LIT(stack_v, stack_b);
  unsigned stack_idx = add_fn(vm, &stack_fn, "stack_alloc");
  assert(air_vm_exec(vm, stack_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 7);
  air_vm_free(vm);
}

/* ---- general program: data segments, imports, indirect calls -------- */

typedef struct {
  uint8_t bytes[64];
  size_t len;
  unsigned calls;
} EmitCtx;

static AirInterpretStatus host_emit(AirBcVm *vm, void *ctx, const uint64_t *args,
                                    size_t argc, uint64_t *result) {
  EmitCtx *emit = ctx;
  ++emit->calls;
  if (argc < 2) return AIR_INTERPRET_INVALID;
  if (args[1] > sizeof emit->bytes) return AIR_INTERPRET_MEMORY_BOUNDS;
  AirInterpretStatus st = air_vm_read(vm, args[0], emit->bytes, (size_t)args[1]);
  if (st != AIR_INTERPRET_OK) return st;
  emit->len = (size_t)args[1];
  *result = args[1];
  return AIR_INTERPRET_OK;
}

static void test_general_program(void) {
  EmitCtx emit = {0};
  HookCtx hooks = {0};
  AirVmConfig cfg = {.mode = AIR_VM_MODE_INTERPRET};
  AirBcVm *vm = new_vm(&cfg);
  assert(air_vm_register_import(vm, "host_scale", host_scale, &hooks, NULL)
         == AIR_INTERPRET_OK);
  assert(air_vm_register_import(vm, "host_emit", host_emit, &emit, NULL)
         == AIR_INTERPRET_OK);

  /* scale(x) = x * 2 + 1 */
  AirValue scale_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_IMM, .type=AIR_U64, .imm=2},
    {.op=AIR_MUL, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},
    {.op=AIR_ADD, .type=AIR_U64, .a=2, .b=3},
  };
  AirBlock scale_b[] = {{.start=0, .end=5, .exit=AIR_RET, .result=4}};
  AirFunction scale = LIT(scale_v, scale_b);
  scale.argc = 1;
  unsigned scale_idx = add_fn(vm, &scale, "scale");

  /* sum_to(n) = n == 0 ? 0 : n + sum_to(n - 1) */
  AirCall sum_calls[] = {{.is_short=1, .nargs=1, .arg_start=0}};
  AirCallArg sum_args[] = {{.val=6}};
  AirValue sum_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_IMM, .type=AIR_U64, .imm=0},
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=0, .b=1, .aux=AIR_CC_NE},
    {.op=AIR_IMM, .type=AIR_U64, .imm=0},
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},
    {.op=AIR_SUB, .type=AIR_U64, .a=4, .b=5},
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},
    {.op=AIR_ADD, .type=AIR_U64, .a=4, .b=7},
  };
  AirBlock sum_b[] = {
    {.start=0, .end=3, .exit=AIR_JNZ, .result=2, .target=2},
    {.start=3, .end=4, .exit=AIR_RET, .result=3},
    {.start=4, .end=9, .exit=AIR_RET, .result=8},
  };
  AirFunction sum_to = LIT(sum_v, sum_b);
  sum_to.argc = 1;
  sum_to.calls = sum_calls;
  sum_to.ncalls = 1;
  sum_to.call_args = sum_args;
  sum_to.ncall_args = 1;
  unsigned sum_idx = add_fn(vm, &sum_to, "sum_to");
  sum_calls[0].short_data_idx = (int)sum_idx;

  /* Import stubs are ordinary call targets with no AIR body. */
  unsigned scale_stub = 0, emit_stub = 0;
  assert(air_vm_add_import_function(vm, "host_scale_stub", "host_scale", 1, 0,
                                    AIR_U64, &scale_stub) == AIR_INTERPRET_OK);
  assert(air_vm_add_import_function(vm, "host_emit_stub", "host_emit", 2, 0,
                                    AIR_U64, &emit_stub) == AIR_INTERPRET_OK);
  assert(air_vm_function_import(vm, scale_stub) >= 0);

  /* leaf(x) = host_scale(x) + 1 */
  AirCall leaf_calls[] = {{.is_short=1, .short_data_idx=(int)scale_stub,
                           .nargs=1, .arg_start=0}};
  AirCallArg leaf_args[] = {{.val=0}};
  AirValue leaf_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},
    {.op=AIR_ADD, .type=AIR_U64, .a=1, .b=2},
  };
  AirBlock leaf_b[] = {{.start=0, .end=4, .exit=AIR_RET, .result=3}};
  AirFunction leaf = LIT(leaf_v, leaf_b);
  leaf.argc = 1;
  leaf.calls = leaf_calls;
  leaf.ncalls = 1;
  leaf.call_args = leaf_args;
  leaf.ncall_args = 1;
  unsigned leaf_idx = add_fn(vm, &leaf, "leaf");

  /* main(seed): indirect scale, direct leaf, recursive sum, host emit. */
  AirCall main_calls[] = {
    {.is_short=0, .nargs=1, .arg_start=0},
    {.is_short=1, .nargs=1, .arg_start=1},
    {.is_short=1, .nargs=1, .arg_start=2},
    {.is_short=1, .nargs=2, .arg_start=3},
  };
  AirCallArg main_args[] = {{.val=0}, {.val=3}, {.val=5}, {.val=7}, {.val=8}};
  AirValue main_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_DATA_ADDR, .type=AIR_U64, .aux=0, .imm=0},
    {.op=AIR_LOAD, .type=AIR_U64, .a=1, .aux=8},
    {.op=AIR_CALL, .type=AIR_U64, .a=2, .aux=0},
    {.op=AIR_CALL, .type=AIR_U64, .aux=1},
    {.op=AIR_IMM, .type=AIR_U64, .imm=5},
    {.op=AIR_CALL, .type=AIR_U64, .aux=2},
    {.op=AIR_DATA_ADDR, .type=AIR_U64, .aux=0, .imm=16},
    {.op=AIR_IMM, .type=AIR_U64, .imm=8},
    {.op=AIR_CALL, .type=AIR_U64, .aux=3},
    {.op=AIR_XOR, .type=AIR_U64, .a=4, .b=6},
    {.op=AIR_XOR, .type=AIR_U64, .a=10, .b=9},
  };
  AirBlock main_b[] = {{.start=0, .end=12, .exit=AIR_RET, .result=11}};
  AirFunction main_fn = LIT(main_v, main_b);
  main_fn.argc = 1;
  main_fn.calls = main_calls;
  main_fn.ncalls = 4;
  main_fn.call_args = main_args;
  main_fn.ncall_args = 5;
  main_calls[1].short_data_idx = (int)leaf_idx;
  main_calls[2].short_data_idx = (int)sum_idx;
  main_calls[3].short_data_idx = (int)emit_stub;
  unsigned main_idx = add_fn(vm, &main_fn, "main");

  /* Legacy indirect call: with no code window the operand is a raw index. */
  AirCall legacy_calls[] = {{.is_short=0, .nargs=1, .arg_start=0}};
  AirCallArg legacy_args[] = {{.val=1}};
  AirValue legacy_v[] = {
    {.op=AIR_IMM, .type=AIR_U64, .imm=scale_idx},
    {.op=AIR_IMM, .type=AIR_U64, .imm=21},
    {.op=AIR_CALL, .type=AIR_U64, .a=0, .aux=0},
  };
  AirBlock legacy_b[] = {{.start=0, .end=3, .exit=AIR_RET, .result=2}};
  AirFunction legacy = LIT(legacy_v, legacy_b);
  legacy.calls = legacy_calls;
  legacy.ncalls = 1;
  legacy.call_args = legacy_args;
  legacy.ncall_args = 1;
  unsigned legacy_idx = add_fn(vm, &legacy, "legacy_indirect");
  uint64_t legacy_out = 0;
  assert(air_vm_exec(vm, legacy_idx, NULL, 0, 0, &legacy_out, NULL) == AIR_INTERPRET_OK);
  assert(legacy_out == 43); /* scale(21) = 21 * 2 + 1 */

  /* Function table in guest data: [0] = &scale, [16] = "AIRBC-VM". */
  assert(air_vm_set_code_base(vm, UINT64_C(0x100000000)) == AIR_INTERPRET_OK);
  uint8_t data[32] = {0};
  uint64_t scale_addr = air_vm_function_code_addr(vm, scale_idx);
  assert(scale_addr == UINT64_C(0x100000000) + scale_idx * 16u);
  memcpy(data, &scale_addr, sizeof scale_addr);
  memcpy(data + 16, "AIRBC-VM", 8);
  unsigned data_idx = 99;
  uint64_t data_addr = 0;
  assert(air_vm_add_data(vm, data, sizeof data, 16, &data_idx, &data_addr)
         == AIR_INTERPRET_OK);
  assert(data_idx == 0 && data_addr >= 16);

  uint64_t out = 0;
  uint64_t seed = 7;
  assert(air_vm_exec(vm, main_idx, &seed, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  /* scale(7)=15, leaf(15)=46+1=47, sum_to(5)=15, emit=8. */
  assert(out == (47u ^ 15u ^ 8u));
  assert(hooks.import_calls == 1);
  assert(emit.calls == 1 && emit.len == 8 && !memcmp(emit.bytes, "AIRBC-VM", 8));

  seed = 0;
  assert(air_vm_exec(vm, main_idx, &seed, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  /* scale(0)=1, leaf(1)=4+1=5, sum_to(5)=15, emit=8. */
  assert(out == (5u ^ 15u ^ 8u));
  assert(hooks.import_calls == 2 && emit.calls == 2);

  /* Import stubs are callable as the entry function too. */
  uint64_t stub_arg = 7;
  assert(air_vm_exec(vm, scale_stub, &stub_arg, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 22);

  /* Indirect calls stay opt-in: without a code base the pointer value is
   * out of range and reports INVALID instead of silently calling 0. */
  assert(air_vm_set_code_base(vm, 0) == AIR_INTERPRET_OK);
  assert(air_vm_exec(vm, main_idx, &seed, 1, 0, &out, NULL) == AIR_INTERPRET_INVALID);
  assert(air_vm_set_code_base(vm, UINT64_C(0x100000001)) == AIR_INTERPRET_INVALID);

  /* Unmapped data indices retain the historical raw immediate meaning. */
  AirValue raw_v[] = {
    {.op=AIR_DATA_ADDR, .type=AIR_U64, .aux=7, .imm=99},
    {.op=AIR_SHORT_ADDR, .type=AIR_U64, .aux=8, .imm=7},
  };
  AirBlock raw_b[] = {{.start=0, .end=2, .exit=AIR_RET, .result=1}};
  AirFunction raw = LIT(raw_v, raw_b);
  unsigned raw_idx = add_fn(vm, &raw, "raw");
  assert(air_vm_exec(vm, raw_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 7);

  /* Recursion beyond the configured depth reports CALL_DEPTH, not a crash. */
  AirVmConfig shallow = {.max_depth = 4, .mode = AIR_VM_MODE_INTERPRET};
  AirBcVm *vm2 = new_vm(&shallow);
  unsigned sum2 = add_fn(vm2, &sum_to, "sum_to");
  sum_calls[0].short_data_idx = (int)sum2;
  uint64_t n = 64;
  assert(air_vm_exec(vm2, sum2, &n, 1, 0, &out, NULL) == AIR_INTERPRET_CALL_DEPTH);
  air_vm_free(vm2);
  air_vm_free(vm);
}

/* ---- computed block dispatch ---------------------------------------- */

static void test_jmpi(void) {
  AirBcVm *vm = new_vm(NULL);
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64},                        /* 0 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=0},                /* 1 */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=0, .b=1, .aux=AIR_CC_EQ}, /* 2 */
    {.op=AIR_LADDR, .type=AIR_U64, .aux=1},              /* 3 */
    {.op=AIR_LADDR, .type=AIR_U64, .aux=2},              /* 4 */
    {.op=AIR_SELECT, .type=AIR_U64, .a=2, .b=3, .c=4},   /* 5 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=10},               /* 6 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=20},               /* 7 */
  };
  AirBlock b[] = {
    {.start=0, .end=6, .exit=AIR_JMPI, .result=5},
    {.start=6, .end=7, .exit=AIR_RET, .result=6},
    {.start=7, .end=8, .exit=AIR_RET, .result=7},
  };
  AirFunction fn = LIT(v, b);
  fn.argc = 1;
  unsigned idx = add_fn(vm, &fn, "dispatch");
  uint64_t out = 0;
  uint64_t zero = 0, one = 1;
  assert(air_vm_exec(vm, idx, &zero, 1, 0, &out, NULL) == AIR_INTERPRET_OK && out == 10);
  assert(air_vm_exec(vm, idx, &one, 1, 0, &out, NULL) == AIR_INTERPRET_OK && out == 20);
  air_vm_free(vm);
}

/* ---- V128 memory forms ---------------------------------------------- */

static void test_v128(void) {
  AirBcVm *vm = new_vm(NULL);
  uint64_t base = 0;
  assert(air_vm_alloc(vm, 64, 16, &base) == AIR_INTERPRET_OK);
  uint8_t lhs[16], rhs[16];
  for (unsigned i = 0; i < 16; ++i) { lhs[i] = (uint8_t)(i * 3u); rhs[i] = (uint8_t)(i * 5u); }
  assert(air_vm_write(vm, base, lhs, 16) == AIR_INTERPRET_OK);
  assert(air_vm_write(vm, base + 16, rhs, 16) == AIR_INTERPRET_OK);

  AirValue bin_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_ARG, .type=AIR_U64, .imm=2},
    {.op=AIR_V128_BIN_MEM, .type=AIR_U64, .a=0, .b=1, .c=2, .aux=AIR_VEC_AND},
  };
  AirBlock bin_b[] = {{.start=0, .end=4, .exit=AIR_RET, .result=3}};
  AirFunction bin = LIT(bin_v, bin_b);
  bin.argc = 3;
  unsigned bin_idx = add_fn(vm, &bin, "v128_and");
  uint64_t args[3] = {base + 32, base, base + 16};
  uint64_t out = 0;
  assert(air_vm_exec(vm, bin_idx, args, 3, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == base + 32);
  uint8_t got[16];
  assert(air_vm_read(vm, base + 32, got, 16) == AIR_INTERPRET_OK);
  for (unsigned i = 0; i < 16; ++i) assert(got[i] == (uint8_t)(lhs[i] & rhs[i]));

  AirValue mask_v[] = {{.op=AIR_ARG, .type=AIR_U64},
                       {.op=AIR_X64_V128_MOVEMASK, .type=AIR_U64, .a=0}};
  AirBlock mask_b[] = {{.start=0, .end=2, .exit=AIR_RET, .result=1}};
  AirFunction mask = LIT(mask_v, mask_b);
  mask.argc = 1;
  unsigned mask_idx = add_fn(vm, &mask, "v128_mask");
  uint64_t src = base + 32;
  assert(air_vm_exec(vm, mask_idx, &src, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  uint64_t want_mask = 0;
  for (unsigned i = 0; i < 16; ++i) want_mask |= (uint64_t)((got[i] >> 7) & 1u) << i;
  assert(out == want_mask);

  AirValue shr_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_X64_V128_SHR_BYTES, .type=AIR_U64, .a=0, .b=1, .aux=5},
  };
  AirBlock shr_b[] = {{.start=0, .end=3, .exit=AIR_RET, .result=2}};
  AirFunction shr = LIT(shr_v, shr_b);
  shr.argc = 2;
  unsigned shr_idx = add_fn(vm, &shr, "v128_shr");
  uint64_t shr_args[2] = {base + 48, base + 32};
  assert(air_vm_exec(vm, shr_idx, shr_args, 2, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(air_vm_read(vm, base + 48, got, 16) == AIR_INTERPRET_OK);
  for (unsigned i = 0; i < 16; ++i) assert(got[i] == (i + 5 < 16 ? (uint8_t)(lhs[i + 5] & rhs[i + 5]) : 0));

  AirValue cmp_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_ARG, .type=AIR_U64, .imm=2},
    {.op=AIR_V128_LANE_MEM, .type=AIR_U64, .a=0, .b=1, .c=2, .aux=AIR_LANE_CMPEQ|AIR_LANE_MEM_LE, .imm=1},
  };
  AirBlock cmp_b[] = {{.start=0, .end=4, .exit=AIR_RET, .result=3}};
  AirFunction cmp = LIT(cmp_v, cmp_b);
  cmp.argc = 3;
  unsigned cmp_idx = add_fn(vm, &cmp, "v128_cmp");
  uint64_t cmp_args[3] = {base + 48, base, base + 16};
  assert(air_vm_exec(vm, cmp_idx, cmp_args, 3, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(air_vm_read(vm, base + 48, got, 16) == AIR_INTERPRET_OK);
  for (unsigned i = 0; i < 16; ++i) assert(got[i] == (lhs[i] == rhs[i] ? 0xff : 0x00));
  air_vm_free(vm);
}

/* Independent byte-significance oracle: never reinterpret bytes as a
 * host integer. Reversing significance yields a distinct big-endian model. */
static int cmp_bytes(const uint8_t *x, const uint8_t *y, unsigned w,
                     unsigned code, int le) {
  if (code<3 || code==9) return memcmp(x,y,w)==0;
  for (unsigned j=0;j<w;j++) {
    unsigned k=le?w-j-1:j;
    unsigned a=x[k], b=y[k];
    if (!j) { a^=0x80; b^=0x80; }
    if (a!=b) return a>b;
  }
  return code<6;
}

static void test_explicit_le_lane_compare(void) {
  unsigned different_order=0;
  for (unsigned bytes=16;bytes<=32;bytes*=2) {
    for (unsigned code=0;code<10;code++) {
      unsigned width=code==9?8:1u<<(code%3);
      unsigned kind=code<3||code==9?AIR_LANE_CMPEQ:code<6?AIR_LANE_CMPSGE:AIR_LANE_CMPSGT;
      assert(air_lane_compare_kind(code)==kind && air_lane_compare_width(code)==width);
      AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},
        {.op=AIR_ARG,.type=AIR_U64,.imm=1},
        {.op=AIR_ARG,.type=AIR_U64,.imm=2},
        {.op=bytes==16?AIR_V128_LANE_MEM:AIR_V256_LANE_MEM,.type=AIR_U64,
         .a=0,.b=1,.c=2,.aux=kind|AIR_LANE_MEM_LE,.imm=width}};
      AirBlock b[]={{.end=4,.exit=AIR_RET,.result=3}};
      AirFunction f=LIT(v,b);
      f.argc=3; f.vcap=4; f.bcap=1; f.is_aot=1; f.march_explicit=1;
      uint8_t pf64[3]={0}; f.param_f64=pf64;
      if (bytes==32) { f.target_features=AIR_FEATURE_AVX2; f.use_avx=1; }
      char name[32]; snprintf(name,sizeof name,"cmp_%u_%u",bytes,code);
      AirBcVm *vm=new_vm(NULL);
      uint64_t base=0,out=0;
      assert(air_vm_alloc(vm,96,16,&base)==AIR_INTERPRET_OK);
      unsigned idx=add_fn(vm,&f,name);
      for (unsigned k=0;k<4;k++) {
        AirTarget targets[]={AIR_TARGET_AARCH64,AIR_TARGET_RV64,AIR_TARGET_S390X,AIR_TARGET_WASM64};
        AirMachineCode mc={0}; AirCompileError error={0};
        assert(!air_compile_detailed(targets[k],&f,&mc,NULL,&error));
        assert(mc.bytes==NULL && mc.size==0 && error.message &&
               strstr(error.message,"explicit little-endian vector comparison"));
      }
#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
      AirMachineCode mc={0};
      assert(air_compile_copy(AIR_TARGET_X64_SYSV,&f,&mc));
      void *mem=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
      assert(mem!=MAP_FAILED);
      memcpy(mem,mc.bytes,mc.size);
      assert(mprotect(mem,mc.size,PROT_READ|PROT_EXEC)==0);
      uint64_t (*native)(void*,void*,void*)=(uint64_t (*)(void*,void*,void*))mem;
#endif
      for (unsigned trial=0;trial<128;trial++) {
        uint8_t in[96],want[96],got[96];
        for (unsigned j=0;j<96;j++)
          in[j]=(uint8_t)(trial*71+j*53+(j^trial)*11);
        if (!(trial%4)) memcpy(in+40,in,bytes); /* equal */
        if (trial%4==1 && width>1) {
          in[0]=0x80; in[width-1]=0;
          in[40]=0; in[40+width-1]=0x80;
        }
        memcpy(want,in,96);
        /* Writes overlap lhs or rhs on alternating trials. */
        unsigned dst=trial%2?7:43;
        for (unsigned j=0;j<bytes;j+=width) {
          int le=cmp_bytes(in+j,in+40+j,width,code,1);
          int be=cmp_bytes(in+j,in+40+j,width,code,0);
          different_order+=(le!=be);
          memset(want+dst+j,le?0xff:0,width);
        }
        assert(air_vm_write(vm,base,in,96)==AIR_INTERPRET_OK);
        uint64_t args[]={base+dst,base,base+40};
        assert(air_vm_exec(vm,idx,args,3,0,&out,NULL)==AIR_INTERPRET_OK);
        assert(out==base+dst && air_vm_read(vm,base,got,96)==AIR_INTERPRET_OK);
        assert(!memcmp(got,want,96));
#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
        if (bytes==16 || __builtin_cpu_supports("avx2")) {
          assert(native(in+dst,in,in+40)==(uint64_t)(uintptr_t)(in+dst));
          assert(!memcmp(in,want,96));
        }
#endif
      }
#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
      munmap(mem,mc.size); free(mc.bytes);
#endif
      air_vm_free(vm);
    }
  }
  assert(different_order>0);
}

/* ---- segment (TLS) windows ------------------------------------------- */

static void test_segments(void) {
  AirBcVm *vm = new_vm(NULL);
  uint64_t base = 0;
  assert(air_vm_alloc(vm, 64, 16, &base) == AIR_INTERPRET_OK);
  uint64_t word = UINT64_C(0x123456789abcdef0);
  assert(air_vm_write(vm, base + 8, &word, 8) == AIR_INTERPRET_OK);

  AirValue ld_v[] = {{.op=AIR_SEG_LOAD, .type=AIR_U64, .aux=0, .imm=8}};
  AirBlock ld_b[] = {{.start=0, .end=1, .exit=AIR_RET, .result=0}};
  AirFunction ld = LIT(ld_v, ld_b);
  unsigned ld_idx = add_fn(vm, &ld, "tls_load");
  uint64_t out = 0;
  /* No segment base: explicit UNSUPPORTED, never the host's TLS. */
  assert(air_vm_exec(vm, ld_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_UNSUPPORTED);
  assert(air_vm_set_segment_base(vm, 0, base) == AIR_INTERPRET_OK);
  assert(air_vm_exec(vm, ld_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == word);

  AirValue st_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_X64_SEG_STORE, .type=AIR_U64, .a=0, .b=1, .aux=4, .imm=1},
    {.op=AIR_IMM, .type=AIR_U64, .imm=16},
    {.op=AIR_X64_SEG_LOAD, .type=AIR_U64, .a=3, .aux=4, .imm=1},
  };
  AirBlock st_b[] = {{.start=0, .end=5, .exit=AIR_RET, .result=4}};
  AirFunction st = LIT(st_v, st_b);
  st.argc = 2;
  unsigned st_idx = add_fn(vm, &st, "gs_roundtrip");
  uint64_t args[2] = {16, UINT64_C(0xdeadbeef)};
  assert(air_vm_exec(vm, st_idx, args, 2, 0, &out, NULL) == AIR_INTERPRET_UNSUPPORTED);
  assert(air_vm_set_segment_base(vm, 1, base) == AIR_INTERPRET_OK);
  assert(air_vm_exec(vm, st_idx, args, 2, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == UINT64_C(0xdeadbeef));
  uint32_t raw = 0;
  assert(air_vm_read(vm, base + 16, &raw, 4) == AIR_INTERPRET_OK);
  assert(raw == UINT64_C(0xdeadbeef));
  air_vm_free(vm);
}

/* ---- conformance: VM interpreter vs the native JIT ------------------- */

static uint64_t run_native_oracle(const AirFunction *fn, const uint64_t *args,
                                  size_t argc, int *used_native) {
  AirBytecodeBuffer enc = {0};
  AirBytecodeError err = {0};
  assert(air_bytecode_encode(fn, &enc, &err) == AIR_BYTECODE_OK);
  AirBytecodeProgram *prog = air_bytecode_decode(enc.bytes, enc.size, &err);
  air_bytecode_buffer_dispose(&enc);
  assert(prog);
  uint64_t out = 0;
  AirBytecodeRunPath path = AIR_BYTECODE_PATH_NONE;
  assert(air_bytecode_run(prog, args, argc, 1000000, AIR_BYTECODE_ALLOW_HOST_JIT,
                          &out, &path) == AIR_INTERPRET_OK);
  *used_native = path == AIR_BYTECODE_PATH_NATIVE;
  air_bytecode_program_free(prog);
  return out;
}

static void check_native_conformance(AirBcVm *vm, const AirFunction *fn,
                                     const uint64_t *args, size_t argc) {
  unsigned idx = add_fn(vm, fn, "conformance");
  uint64_t vm_out = 0, interp_out = 0, native_out = 0;
  AirInterpretStatus vst = air_vm_exec(vm, idx, args, argc, 0, &vm_out, NULL);
  if (vst != AIR_INTERPRET_OK) {
    fprintf(stderr, "conformance VM failure: %s nv=%u argc=%zu",
            air_interpret_status_name(vst), fn->nv, argc);
    for (size_t k = 0; k < argc && k < 3; ++k)
      fprintf(stderr, " arg%zu=%llu", k, (unsigned long long)args[k]);
    fputc('\n', stderr);
    abort();
  }
  assert(air_interpret_scalar(fn, args, argc, 1000000, &interp_out) == AIR_INTERPRET_OK);
  int used_native = 0;
  native_out = run_native_oracle(fn, args, argc, &used_native);
  assert(vm_out == interp_out);
  assert(vm_out == native_out);
#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__) && \
    !defined(AIR_BYTECODE_DISABLE_NATIVE)
  /* On the only host with a native AIRBC path the fast path must really run. */
  assert(used_native);
#else
  (void)used_native;
#endif
}

static void test_conformance(void) {
  AirBcVm *vm = new_vm(NULL);
  const uint64_t vectors[][3] = {
    {0, 0, 0}, {1, 2, 3}, {7, 11, 13},
    {UINT64_C(0xffffffffffffffff), 1, 2},
    {UINT64_C(0x8000000000000000), UINT64_C(0x7fffffffffffffff), 9},
  };
  size_t nvec = AIR_ARRAY_COUNT(vectors);
  for (size_t i = 0; i < nvec; ++i) {
    /* Straight-line arithmetic. Every value must be in the native
     * admission list, including unreachable ones. */
    AirValue v[] = {
      {.op=AIR_ARG, .type=AIR_U64},
      {.op=AIR_ARG, .type=AIR_U64, .imm=1},
      {.op=AIR_ARG, .type=AIR_U64, .imm=2},
      {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=1},
      {.op=AIR_MUL, .type=AIR_U64, .a=3, .b=2},
      {.op=AIR_SUB, .type=AIR_U64, .a=0, .b=1},
      {.op=AIR_XOR, .type=AIR_U64, .a=4, .b=5},
      {.op=AIR_ICMP, .type=AIR_BOOL, .a=4, .b=5, .aux=AIR_CC_ULT},
    };
    AirBlock b[] = {{.start=0, .end=8, .exit=AIR_RET, .result=6}};
    AirFunction fn = LIT(v, b);
    fn.argc = 3;
    check_native_conformance(vm, &fn, vectors[i], 3);
  }
  for (size_t i = 0; i < nvec; ++i) {
    /* Forward diamond: JNZ must go strictly forward and test a BOOL. */
    AirValue v[] = {
      {.op=AIR_ARG, .type=AIR_U64},
      {.op=AIR_IMM, .type=AIR_U64, .imm=0},
      {.op=AIR_ICMP, .type=AIR_BOOL, .a=0, .b=1, .aux=AIR_CC_NE},
      {.op=AIR_IMM, .type=AIR_U64, .imm=100},
      {.op=AIR_ARG, .type=AIR_U64},
      {.op=AIR_IMM, .type=AIR_U64, .imm=2},
      {.op=AIR_MUL, .type=AIR_U64, .a=4, .b=5},
    };
    AirBlock b[] = {
      {.start=0, .end=3, .exit=AIR_JNZ, .result=2, .target=2},
      {.start=3, .end=4, .exit=AIR_RET, .result=3},
      {.start=4, .end=7, .exit=AIR_RET, .result=6},
    };
    AirFunction fn = LIT(v, b);
    fn.argc = 1;
    check_native_conformance(vm, &fn, vectors[i], 1);
  }
  for (size_t i = 0; i < nvec; ++i) {
    /* JMP chain with unary ops; SSA values stay block-local. */
    AirValue v[] = {
      {.op=AIR_ARG, .type=AIR_U64},
      {.op=AIR_ARG, .type=AIR_U64},
      {.op=AIR_BNOT, .type=AIR_U64, .a=1},
      {.op=AIR_ZERO, .type=AIR_BOOL, .a=2},
      {.op=AIR_COPY, .type=AIR_U64, .a=2},
    };
    AirBlock b[] = {
      {.start=0, .end=1, .exit=AIR_JMP, .target=1},
      {.start=1, .end=5, .exit=AIR_RET, .result=4},
    };
    AirFunction fn = LIT(v, b);
    fn.argc = 1;
    check_native_conformance(vm, &fn, vectors[i], 1);
  }
  air_vm_free(vm);
}

/* ---- variadic traversal (AIR_SYSV_VA_START) ------------------------- */

/* The source is intentionally unaligned. AIR_ARG must refer to the callee's
 * writable stack copy; a variadic MEMORY argument must not occupy a GP slot. */
static void test_overaligned_memory_abi(void) {
  AirBcVm *vm = new_vm(NULL);
  uint64_t buf, out, saved_sp = vm->guest_sp;
  CHECK(air_vm_alloc(vm, 96, 16, &buf) == AIR_INTERPRET_OK);
  uint64_t src = buf + 1;
  CHECK(air_vm_store_scalar(vm, src, 8, 0, 0x8100) == AIR_INTERPRET_OK);
  AirValue fv[] = {
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=63},
    {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8},
    {.op=AIR_IMM,.type=AIR_U64,.imm=23},
    {.op=AIR_STORE,.type=AIR_U64,.a=0,.b=4,.aux=8},
    {.op=AIR_OR,.type=AIR_U64,.a=2,.b=3}
  };
  AirBlock fb[] = {{.start=0,.end=7,.exit=AIR_RET,.result=6}};
  AirFunction fixed = LIT(fv,fb);
  AirStackArg mem[] = {{.size=64,.align=64}};
  uint8_t gp[1]={0};
  fixed.argc=1; fixed.param_stack=mem; fixed.param_f64=gp;
  unsigned fi=add_fn(vm,&fixed,"aligned_arg");
  for (int i=0;i<3;i++) {
    CHECK(air_vm_exec(vm,fi,&src,1,0,&out,NULL)==AIR_INTERPRET_OK && out==0x8100);
    CHECK(air_vm_load_scalar(vm,src,8,0,0,&out)==AIR_INTERPRET_OK && out==0x8100);
    CHECK(vm->guest_sp==saved_sp);
  }

  /* u64(n,...): read the aggregate at overflow_arg_area and the next GP at
   * reg_save_area+8; both should still match after a nested call. */
  AirValue av[] = {
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)(int64_t)-32},
    {.op=AIR_SYSV_VA_START,.type=AIR_U64,.a=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=8},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=2},
    {.op=AIR_LOAD,.type=AIR_U64,.a=3,.aux=8},             /* overflow ptr */
    {.op=AIR_LOAD,.type=AIR_U64,.a=4,.aux=8},
    {.op=AIR_IMM,.type=AIR_U64,.imm=63},
    {.op=AIR_AND,.type=AIR_U64,.a=4,.b=6},               /* alignment residue */
    {.op=AIR_ADD,.type=AIR_U64,.a=3,.b=2},
    {.op=AIR_LOAD,.type=AIR_U64,.a=8,.aux=8},             /* register save area */
    {.op=AIR_ADD,.type=AIR_U64,.a=9,.b=2},
    {.op=AIR_LOAD,.type=AIR_U64,.a=10,.aux=8},
    {.op=AIR_OR,.type=AIR_U64,.a=5,.b=7},
    {.op=AIR_XOR,.type=AIR_U64,.a=12,.b=11}
  };
  AirBlock ab[]={{.start=0,.end=14,.exit=AIR_RET,.result=13}};
  AirFunction va=LIT(av,ab);
  va.argc=1; va.is_vararg=1; va.frame_size=32;
  unsigned vi=add_fn(vm,&va,"aligned_va");
  AirValue cv[]={
    {.op=AIR_IMM,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=src},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0x10000},
    {.op=AIR_CALL,.type=AIR_U64,.aux=0}
  };
  AirBlock cb[]={{.start=0,.end=4,.exit=AIR_RET,.result=3}};
  AirCall call={.is_short=1,.short_data_idx=(int)vi,.nargs=3};
  AirCallArg args[]={{.val=0},{.val=1,.on_stack={64,64}},{.val=2}};
  AirFunction caller=LIT(cv,cb);
  caller.calls=&call; caller.ncalls=1; caller.call_args=args; caller.ncall_args=3;
  unsigned ci=add_fn(vm,&caller,"aligned_caller");
  CHECK(air_vm_exec(vm,ci,NULL,0,0,&out,NULL)==AIR_INTERPRET_OK && out==0x18100);
  CHECK(vm->guest_sp==saved_sp);
  args[1].on_stack.align=24;
  CHECK(air_vm_exec(vm,ci,NULL,0,0,&out,NULL)==AIR_INTERPRET_INVALID);
  CHECK(vm->guest_sp==saved_sp);
  air_vm_free(vm);
}

static void test_va_start(void) {
  AirBcVm *vm = new_vm(NULL);

  /* fields(n, ...): pack gp_offset, fp_offset, overflow-frame_base and
   * (reg_save < frame_base) into one word. */
  AirValue fields_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},                             /* 0 */
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-32}, /* 1 */
    {.op=AIR_SYSV_VA_START, .type=AIR_U64, .a=1},             /* 2 */
    {.op=AIR_LOAD, .type=AIR_U32, .a=1, .aux=4},              /* 3 gp */
    {.op=AIR_IMM, .type=AIR_U64, .imm=4},                     /* 4 */
    {.op=AIR_ADD, .type=AIR_U64, .a=1, .b=4},                 /* 5 &fp */
    {.op=AIR_LOAD, .type=AIR_U32, .a=5, .aux=4},              /* 6 fp */
    {.op=AIR_IMM, .type=AIR_U64, .imm=8},                     /* 7 */
    {.op=AIR_ADD, .type=AIR_U64, .a=1, .b=7},                 /* 8 &ov */
    {.op=AIR_LOAD, .type=AIR_U64, .a=8, .aux=8},              /* 9 ov */
    {.op=AIR_IMM, .type=AIR_U64, .imm=16},                    /* 10 */
    {.op=AIR_ADD, .type=AIR_U64, .a=1, .b=10},                /* 11 &rs */
    {.op=AIR_LOAD, .type=AIR_U64, .a=11, .aux=8},             /* 12 rs */
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=0},              /* 13 fb */
    {.op=AIR_SUB, .type=AIR_U64, .a=9, .b=13},                /* 14 ov-fb */
    {.op=AIR_IMM, .type=AIR_U64, .imm=8},                     /* 15 */
    {.op=AIR_SHL, .type=AIR_U64, .a=6, .b=15},                /* 16 fp<<8 */
    {.op=AIR_OR, .type=AIR_U64, .a=3, .b=16},                 /* 17 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=16},                    /* 18 */
    {.op=AIR_SHL, .type=AIR_U64, .a=14, .b=18},               /* 19 */
    {.op=AIR_OR, .type=AIR_U64, .a=17, .b=19},                /* 20 */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=12, .b=13, .aux=AIR_CC_ULT}, /* 21 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=24},                    /* 22 */
    {.op=AIR_SHL, .type=AIR_U64, .a=21, .b=22},               /* 23 */
    {.op=AIR_OR, .type=AIR_U64, .a=20, .b=23},                /* 24 */
  };
  AirBlock fields_b[] = {{.start=0, .end=25, .exit=AIR_RET, .result=24}};
  AirFunction fields = LIT(fields_v, fields_b);
  fields.argc = 1;
  fields.is_vararg = 1;
  fields.frame_size = 32;
  unsigned fields_idx = add_fn(vm, &fields, "va_fields");

  /* values(n, ...): first GP vararg XOR first SSE vararg. */
  AirValue values_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},                             /* 0 */
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-32}, /* 1 */
    {.op=AIR_SYSV_VA_START, .type=AIR_U64, .a=1},             /* 2 */
    {.op=AIR_LOAD, .type=AIR_U32, .a=1, .aux=4},              /* 3 gp */
    {.op=AIR_IMM, .type=AIR_U64, .imm=16},                    /* 4 */
    {.op=AIR_ADD, .type=AIR_U64, .a=1, .b=4},                 /* 5 &rs */
    {.op=AIR_LOAD, .type=AIR_U64, .a=5, .aux=8},              /* 6 rs */
    {.op=AIR_ADD, .type=AIR_U64, .a=6, .b=3},                 /* 7 rs+gp */
    {.op=AIR_LOAD, .type=AIR_U64, .a=7, .aux=8},              /* 8 gp val */
    {.op=AIR_IMM, .type=AIR_U64, .imm=4},                     /* 9 */
    {.op=AIR_ADD, .type=AIR_U64, .a=1, .b=9},                 /* 10 &fp */
    {.op=AIR_LOAD, .type=AIR_U32, .a=10, .aux=4},             /* 11 fp */
    {.op=AIR_LOAD, .type=AIR_U64, .a=5, .aux=8},              /* 12 rs */
    {.op=AIR_ADD, .type=AIR_U64, .a=12, .b=11},               /* 13 rs+fp */
    {.op=AIR_LOAD, .type=AIR_U64, .a=13, .aux=8},             /* 14 fp bits */
    {.op=AIR_XOR, .type=AIR_U64, .a=8, .b=14},                /* 15 */
  };
  AirBlock values_b[] = {{.start=0, .end=16, .exit=AIR_RET, .result=15}};
  AirFunction values = LIT(values_v, values_b);
  values.argc = 1;
  values.is_vararg = 1;
  values.frame_size = 32;
  unsigned values_idx = add_fn(vm, &values, "va_values");

  /* overflow(n, ...): first two overflow stack varargs XORed. */
  AirValue over_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},                             /* 0 */
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-32}, /* 1 */
    {.op=AIR_SYSV_VA_START, .type=AIR_U64, .a=1},             /* 2 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=8},                     /* 3 */
    {.op=AIR_ADD, .type=AIR_U64, .a=1, .b=3},                 /* 4 &ov */
    {.op=AIR_LOAD, .type=AIR_U64, .a=4, .aux=8},              /* 5 ov addr */
    {.op=AIR_LOAD, .type=AIR_U64, .a=5, .aux=8},              /* 6 first */
    {.op=AIR_IMM, .type=AIR_U64, .imm=8},                     /* 7 */
    {.op=AIR_ADD, .type=AIR_U64, .a=5, .b=7},                 /* 8 ov+8 */
    {.op=AIR_LOAD, .type=AIR_U64, .a=8, .aux=8},              /* 9 second */
    {.op=AIR_XOR, .type=AIR_U64, .a=6, .b=9},                 /* 10 */
  };
  AirBlock over_b[] = {{.start=0, .end=11, .exit=AIR_RET, .result=10}};
  AirFunction over = LIT(over_v, over_b);
  over.argc = 1;
  over.is_vararg = 1;
  over.frame_size = 32;
  unsigned over_idx = add_fn(vm, &over, "va_overflow");

  /* Caller: fields(n, a, b, c) with a/b integer and c SSE. */
  AirCall call_rec[] = {{.is_short=1, .nargs=4, .arg_start=0}};
  AirCallArg call_meta[] = {{.val=0}, {.val=1}, {.val=2}, {.val=3, .is_f64=1}};
  AirValue caller_v[] = {
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},   /* 0 n */
    {.op=AIR_IMM, .type=AIR_U64, .imm=11},  /* 1 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=22},  /* 2 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=33},  /* 3 */
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},  /* 4 */
  };
  AirBlock caller_b[] = {{.start=0, .end=5, .exit=AIR_RET, .result=4}};
  AirFunction caller = LIT(caller_v, caller_b);
  caller.calls = call_rec;
  caller.ncalls = 1;
  caller.call_args = call_meta;
  caller.ncall_args = 4;
  unsigned caller_idx = add_fn(vm, &caller, "va_caller");

  uint64_t out = 0;
  /* Entry path: arg classes default to the function ABI (fixed GP here). */
  uint64_t entry_args[4] = {1, 11, 22, 33};
  call_rec[0].short_data_idx = (int)fields_idx;
  assert(air_vm_exec(vm, caller_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  /* gp=8, fp=48, overflow-frame_base=16, reg_save inside the frame. */
  assert(out == UINT64_C(0x01103008));
  assert(air_vm_exec(vm, fields_idx, entry_args, 4, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == UINT64_C(0x01103008));

  /* Mixed GP/SSE varargs read through the register image. */
  call_rec[0].short_data_idx = (int)values_idx;
  assert(air_vm_exec(vm, caller_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == (11u ^ 33u));

  /* Spilling more GP varargs than registers forces stack overflow slots. */
  AirValue spill_v[] = {
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},    /* 0 n */
    {.op=AIR_IMM, .type=AIR_U64, .imm=10},   /* 1 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=20},   /* 2 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=30},   /* 3 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=40},   /* 4 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=50},   /* 5 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=60},   /* 6 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=70},   /* 7 */
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},   /* 8 */
  };
  AirBlock spill_b[] = {{.start=0, .end=9, .exit=AIR_RET, .result=8}};
  AirCall spill_rec[] = {{.is_short=1, .nargs=8, .arg_start=0}};
  AirCallArg spill_meta[8];
  for (unsigned j = 0; j < 8; ++j) spill_meta[j] = (AirCallArg){.val = j};
  AirFunction spill = LIT(spill_v, spill_b);
  spill.calls = spill_rec;
  spill.ncalls = 1;
  spill.call_args = spill_meta;
  spill.ncall_args = 8;
  unsigned spill_idx = add_fn(vm, &spill, "va_spill");
  spill_rec[0].short_data_idx = (int)over_idx;
  assert(air_vm_exec(vm, spill_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == (60u ^ 70u));
  assert(out == (60u ^ 70u));
  air_vm_free(vm);
}

/* ---- stack-passed arguments and aggregate returns ------------------- */

static void test_stack_and_sret(void) {
  AirBcVm *vm = new_vm(NULL);

  /* Callee with two stack-passed word parameters; their homes live above
   * the frame base at +16 and +24. The call-site value of a stack argument
   * is the aggregate's guest address, copied into the incoming block. */
  uint64_t stack_src = 0;
  assert(air_vm_alloc(vm, 16, 8, &stack_src) == AIR_INTERPRET_OK);
  assert(air_vm_store_scalar(vm, stack_src, 8, 0, UINT64_C(0xabcd)) == AIR_INTERPRET_OK);
  assert(air_vm_store_scalar(vm, stack_src + 8, 8, 0, UINT64_C(0x1234)) == AIR_INTERPRET_OK);
  AirStackArg stack_two[2] = {{.size=8, .align=8}, {.size=8, .align=8}};
  AirValue stack_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},                        /* 0 */
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=16},        /* 1 */
    {.op=AIR_LOAD, .type=AIR_U64, .a=1, .aux=8},         /* 2 */
    {.op=AIR_LOAD, .type=AIR_U64, .a=0, .aux=8},         /* 3 */
    {.op=AIR_XOR, .type=AIR_U64, .a=2, .b=3},            /* 4 */
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},                /* 5 */
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=24},        /* 6 */
    {.op=AIR_LOAD, .type=AIR_U64, .a=6, .aux=8},         /* 7 */
    {.op=AIR_LOAD, .type=AIR_U64, .a=5, .aux=8},         /* 8 */
    {.op=AIR_XOR, .type=AIR_U64, .a=7, .b=8},            /* 9 */
    {.op=AIR_OR, .type=AIR_U64, .a=4, .b=9},             /* 10 */
  };
  AirBlock stack_b[] = {{.start=0, .end=11, .exit=AIR_RET, .result=10}};
  AirFunction stack_fn = LIT(stack_v, stack_b);
  stack_fn.argc = 2;
  stack_fn.param_stack = stack_two;
  stack_fn.param_f64 = (uint8_t[]){0, 0};
  unsigned stack_idx = add_fn(vm, &stack_fn, "stack_args");

  AirCall stack_rec[] = {{.is_short=1, .nargs=2, .arg_start=0}};
  AirCallArg stack_meta[] = {{.val=0, .on_stack={.size=8, .align=8}},
                             {.val=1, .on_stack={.size=8, .align=8}}};
  AirValue stack_caller_v[] = {
    {.op=AIR_IMM, .type=AIR_U64, .imm=stack_src},        /* 0 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=stack_src + 8},    /* 1 */
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},               /* 2 */
  };
  AirBlock stack_caller_b[] = {{.start=0, .end=3, .exit=AIR_RET, .result=2}};
  AirFunction stack_caller = LIT(stack_caller_v, stack_caller_b);
  stack_caller.calls = stack_rec;
  stack_caller.ncalls = 1;
  stack_caller.call_args = stack_meta;
  stack_caller.ncall_args = 2;
  unsigned stack_caller_idx = add_fn(vm, &stack_caller, "stack_caller");

  uint64_t out = 0;
  stack_rec[0].short_data_idx = (int)stack_idx;
  assert(air_vm_exec(vm, stack_caller_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 0); /* incoming homes carry the caller's stack copies */

  /* Aggregate return in two register lanes: the callee publishes a padded
   * buffer, the caller's frame home receives the named lanes only. */
  AirValue sret_callee_v[] = {
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-32}, /* 0 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=UINT64_C(0x1122334455667788)},  /* 1 */
    {.op=AIR_STORE, .type=AIR_U64, .a=0, .b=1, .aux=8},               /* 2 */
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-24}, /* 3 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=UINT64_C(0x99aabbccddeeff00)},  /* 4 */
    {.op=AIR_STORE, .type=AIR_U64, .a=3, .b=4, .aux=8},               /* 5 */
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-32}, /* 6 */
  };
  AirBlock sret_callee_b[] = {{.start=0, .end=7, .exit=AIR_RET, .result=6}};
  AirFunction sret_callee = LIT(sret_callee_v, sret_callee_b);
  sret_callee.frame_size = 32;
  sret_callee.sysv_ret_abi = AIR_ABI_INTEGER | (AIR_ABI_SSE << 2);
  unsigned sret_callee_idx = add_fn(vm, &sret_callee, "sret_callee");

  AirCall sret_rec[] = {{.is_short=1, .nargs=0,
                         .sysv_ret_abi=AIR_ABI_INTEGER | (AIR_ABI_SSE << 2),
                         .sysv_ret_offset=-32}};
  AirValue sret_caller_v[] = {
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},                  /* 0 */
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-32}, /* 1 */
    {.op=AIR_LOAD, .type=AIR_U64, .a=1, .aux=8},            /* 2 */
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-24}, /* 3 */
    {.op=AIR_LOAD, .type=AIR_U64, .a=3, .aux=8},            /* 4 */
    {.op=AIR_XOR, .type=AIR_U64, .a=2, .b=4},               /* 5 */
  };
  AirBlock sret_caller_b[] = {{.start=0, .end=6, .exit=AIR_RET, .result=5}};
  AirFunction sret_caller = LIT(sret_caller_v, sret_caller_b);
  sret_caller.frame_size = 32;
  sret_caller.calls = sret_rec;
  sret_caller.ncalls = 1;
  unsigned sret_caller_idx = add_fn(vm, &sret_caller, "sret_caller");
  sret_rec[0].short_data_idx = (int)sret_callee_idx;
  assert(air_vm_exec(vm, sret_caller_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == (UINT64_C(0x1122334455667788) ^ UINT64_C(0x99aabbccddeeff00)));

  /* x87 aggregate lane: a 10-byte payload is copied to the caller home. */
  AirValue x87_callee_v[] = {
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-32}, /* 0 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=UINT64_C(0x4000c90fdaa22168)},  /* 1 */
    {.op=AIR_STORE, .type=AIR_U64, .a=0, .b=1, .aux=8},               /* 2 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=UINT64_C(0x4001)},              /* 3 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=8},                             /* 4 */
    {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=4},                         /* 5 */
    {.op=AIR_STORE, .type=AIR_U64, .a=5, .b=3, .aux=2},               /* 6 */
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-32}, /* 7 */
  };
  AirBlock x87_callee_b[] = {{.start=0, .end=8, .exit=AIR_RET, .result=7}};
  AirFunction x87_callee = LIT(x87_callee_v, x87_callee_b);
  x87_callee.frame_size = 32;
  x87_callee.sysv_ret_abi = AIR_ABI_X87;
  unsigned x87_callee_idx = add_fn(vm, &x87_callee, "x87_callee");

  AirCall x87_rec[] = {{.is_short=1, .nargs=0, .sysv_ret_abi=AIR_ABI_X87,
                        .sysv_ret_offset=-32}};
  AirValue x87_caller_v[] = {
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-32},
    {.op=AIR_LOAD, .type=AIR_U64, .a=1, .aux=8},
  };
  AirBlock x87_caller_b[] = {{.start=0, .end=3, .exit=AIR_RET, .result=2}};
  AirFunction x87_caller = LIT(x87_caller_v, x87_caller_b);
  x87_caller.frame_size = 32;
  x87_caller.calls = x87_rec;
  x87_caller.ncalls = 1;
  unsigned x87_caller_idx = add_fn(vm, &x87_caller, "x87_caller");
  x87_rec[0].short_data_idx = (int)x87_callee_idx;
  assert(air_vm_exec(vm, x87_caller_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == UINT64_C(0x4000c90fdaa22168));
  air_vm_free(vm);
}

/* ---- modeled physical-register pins --------------------------------- */

static void test_pins(void) {
  AirBcVm *vm = new_vm(NULL);
  int pin_regs[] = {10, 11};
  AirValue v[] = {
    {.op=AIR_IMM, .type=AIR_U64, .imm=42},          /* 0 */
    {.op=AIR_PIN_SET, .type=AIR_U64, .a=0, .aux=10},/* 1 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=7},           /* 2 */
    {.op=AIR_PIN_SET, .type=AIR_U64, .a=2, .aux=11},/* 3 */
    {.op=AIR_PIN_GET, .type=AIR_U64, .aux=10},      /* 4 */
    {.op=AIR_PIN_GET, .type=AIR_U64, .aux=11},      /* 5 */
    {.op=AIR_ADD, .type=AIR_U64, .a=4, .b=5},       /* 6 */
    {.op=AIR_PIN_ADDR, .type=AIR_U64, .aux=1},      /* 7 */
    {.op=AIR_LOAD, .type=AIR_U64, .a=7, .aux=8},    /* 8 */
    {.op=AIR_ADD, .type=AIR_U64, .a=6, .b=8},       /* 9 */
  };
  AirBlock b[] = {{.start=0, .end=10, .exit=AIR_RET, .result=9}};
  AirFunction fn = LIT(v, b);
  fn.pin_regs[0] = pin_regs[0];
  fn.pin_regs[1] = pin_regs[1];
  fn.npins = 2;
  fn.frame_size = 16;
  unsigned idx = add_fn(vm, &fn, "pins");
  uint64_t out = 0;
  assert(air_vm_exec(vm, idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 42u + 7u + 7u);

  /* PIN_ADDR without a pin table is an explicit unsupported case. */
  AirValue v2[] = {{.op=AIR_PIN_ADDR, .type=AIR_U64, .aux=0}};
  AirBlock b2[] = {{.start=0, .end=1, .exit=AIR_RET, .result=0}};
  AirFunction fn2 = LIT(v2, b2);
  unsigned idx2 = add_fn(vm, &fn2, "pin_addr_none");
  assert(air_vm_exec(vm, idx2, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_UNSUPPORTED);
  air_vm_free(vm);
}

/* ---- multi-threaded shared memory ------------------------------------ */

static uint64_t vm_read_word(AirBcVm *vm, uint64_t addr) {
  uint64_t word = 0;
  assert(air_vm_read(vm, addr, &word, 8) == AIR_INTERPRET_OK);
  return word;
}

static void test_threads(void) {
  AirVmConfig cfg = {.mode = AIR_VM_MODE_INTERPRET};
  AirBcVm *vm = new_vm(&cfg);
  assert(air_vm_thread_count(vm) == 1);

  uint64_t counter = 0;
  assert(air_vm_alloc(vm, 64, 16, &counter) == AIR_INTERPRET_OK);

  /* worker_rmw(addr, iters): addr[0] += 1 in a loop (atomic RMW). */
  AirValue rmw_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},                                    /* 0 */
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},                            /* 1 */
    {.op=AIR_VSET, .type=AIR_U64, .a=1, .imm=0},                     /* 2 */
    {.op=AIR_VGET, .type=AIR_U64, .imm=0},                           /* 3 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=0},                            /* 4 */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=3, .b=4, .aux=AIR_CC_EQ},      /* 5 */
    {.op=AIR_ARG, .type=AIR_U64},                                    /* 6 addr again */
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},                            /* 7 */
    {.op=AIR_ATOMIC_RMW, .type=AIR_U64, .a=6, .b=7, .aux=8 | (AIR_RMW_ADD << 4)}, /* 8 */
    {.op=AIR_VGET, .type=AIR_U64, .imm=0},                           /* 9 */
    {.op=AIR_SUB, .type=AIR_U64, .a=9, .b=7},                        /* 10 */
    {.op=AIR_VSET, .type=AIR_U64, .a=10, .imm=0},                    /* 11 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=77},                           /* 12 */
  };
  AirVar rmw_slots[] = {{.type=AIR_U64}};
  AirBlock rmw_b[] = {
    {.start=0, .end=3, .exit=AIR_JMP, .target=1},
    {.start=3, .end=6, .exit=AIR_JNZ, .result=5, .target=3},
    {.start=6, .end=12, .exit=AIR_JMP, .target=1},
    {.start=12, .end=13, .exit=AIR_RET, .result=12},
  };
  AirFunction worker_rmw = LIT(rmw_v, rmw_b);
  worker_rmw.argc = 2;
  worker_rmw.vars = rmw_slots;
  worker_rmw.nvars = 1;
  unsigned rmw_idx = add_fn(vm, &worker_rmw, "worker_rmw");

  /* Import stubs for the blocking primitives. */
  unsigned lock_stub = 0, unlock_stub = 0;
  assert(air_vm_add_import_function(vm, "mutex_lock", "__air_mutex_lock", 1, 0,
                                    AIR_U64, &lock_stub) == AIR_INTERPRET_OK);
  assert(air_vm_add_import_function(vm, "mutex_unlock", "__air_mutex_unlock", 1, 0,
                                    AIR_U64, &unlock_stub) == AIR_INTERPRET_OK);

  /* worker_mtx(mtx, counter, iters): plain increment under a host mutex. */
  AirCall mtx_calls[] = {
    {.is_short=1, .short_data_idx=(int)lock_stub, .nargs=1, .arg_start=0},
    {.is_short=1, .short_data_idx=(int)unlock_stub, .nargs=1, .arg_start=1},
  };
  AirCallArg mtx_args[] = {{.val=7}, {.val=15}};
  AirValue mtx_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},                                    /* 0 mtx */
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},                            /* 1 counter */
    {.op=AIR_ARG, .type=AIR_U64, .imm=2},                            /* 2 iters */
    {.op=AIR_VSET, .type=AIR_U64, .a=2, .imm=0},                     /* 3 */
    {.op=AIR_VGET, .type=AIR_U64, .imm=0},                           /* 4 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=0},                            /* 5 */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=4, .b=5, .aux=AIR_CC_EQ},      /* 6 */
    {.op=AIR_ARG, .type=AIR_U64},                                    /* 7 mtx again */
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},                           /* 8 */
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},                            /* 9 counter again */
    {.op=AIR_LOAD, .type=AIR_U64, .a=9, .aux=8},                     /* 10 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},                            /* 11 */
    {.op=AIR_ADD, .type=AIR_U64, .a=10, .b=11},                      /* 12 */
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},                            /* 13 counter again */
    {.op=AIR_STORE, .type=AIR_U64, .a=13, .b=12, .aux=8},            /* 14 */
    {.op=AIR_ARG, .type=AIR_U64},                                    /* 15 mtx again */
    {.op=AIR_CALL, .type=AIR_U64, .aux=1},                           /* 16 */
    {.op=AIR_VGET, .type=AIR_U64, .imm=0},                           /* 17 */
    {.op=AIR_SUB, .type=AIR_U64, .a=17, .b=11},                      /* 18 */
    {.op=AIR_VSET, .type=AIR_U64, .a=18, .imm=0},                    /* 19 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=99},                           /* 20 */
  };
  AirVar mtx_slots[] = {{.type=AIR_U64}};
  AirBlock mtx_b[] = {
    {.start=0, .end=4, .exit=AIR_JMP, .target=1},
    {.start=4, .end=7, .exit=AIR_JNZ, .result=6, .target=3},
    {.start=7, .end=20, .exit=AIR_JMP, .target=1},
    {.start=20, .end=21, .exit=AIR_RET, .result=20},
  };
  AirFunction worker_mtx = LIT(mtx_v, mtx_b);
  worker_mtx.argc = 3;
  worker_mtx.vars = mtx_slots;
  worker_mtx.nvars = 1;
  worker_mtx.calls = mtx_calls;
  worker_mtx.ncalls = 2;
  worker_mtx.call_args = mtx_args;
  worker_mtx.ncall_args = 2;
  unsigned mtx_idx = add_fn(vm, &worker_mtx, "worker_mtx");

  uint64_t mtx = 0;
  assert(air_vm_alloc(vm, 8, 8, &mtx) == AIR_INTERPRET_OK);

  enum { THREADS = 4, ITERS = 2500 };
  AirBcVm *children[THREADS];
  uint64_t args[2] = {counter, ITERS};
  for (unsigned t = 0; t < THREADS; ++t) {
    assert(air_vm_spawn(vm, rmw_idx, args, 2, 0, &children[t]) == AIR_INTERPRET_OK);
  }
  for (unsigned t = 0; t < THREADS; ++t) {
    uint64_t ignored = 0;
    AirInterpretStatus jst = air_vm_join(children[t], &ignored, NULL);
    if (jst != AIR_INTERPRET_OK) fprintf(stderr, "join %u: %s\n", t, air_interpret_status_name(jst));
    assert(jst == AIR_INTERPRET_OK);
  }
  assert(air_vm_thread_count(vm) == 1);
  assert(vm_read_word(vm, counter) == (uint64_t)THREADS * ITERS);

  /* Sequential oracle: the very same program replayed serially on the same
   * address space must reproduce the concurrent total. */
  assert(air_vm_store_scalar(vm, counter, 8, 0, 0) == AIR_INTERPRET_OK);
  for (unsigned t = 0; t < THREADS; ++t) {
    uint64_t one = 0;
    assert(air_vm_exec(vm, rmw_idx, args, 2, 0, &one, NULL) == AIR_INTERPRET_OK);
  }
  assert(vm_read_word(vm, counter) == (uint64_t)THREADS * ITERS);

  /* Mutex import: plain load/store critical section, N threads. */
  assert(air_vm_store_scalar(vm, counter, 8, 0, 0) == AIR_INTERPRET_OK);
  uint64_t mtx_args_run[3] = {mtx, counter, ITERS};
  for (unsigned t = 0; t < THREADS; ++t) {
    assert(air_vm_spawn(vm, mtx_idx, mtx_args_run, 3, 0, &children[t])
           == AIR_INTERPRET_OK);
  }
  for (unsigned t = 0; t < THREADS; ++t) {
    uint64_t ignored = 0;
    assert(air_vm_join(children[t], &ignored, NULL) == AIR_INTERPRET_OK);
  }
  assert(vm_read_word(vm, counter) == (uint64_t)THREADS * ITERS);

  /* Same-program sequential oracle for the mutex variant. */
  assert(air_vm_store_scalar(vm, counter, 8, 0, 0) == AIR_INTERPRET_OK);
  for (unsigned t = 0; t < THREADS; ++t) {
    uint64_t one = 0;
    assert(air_vm_exec(vm, mtx_idx, mtx_args_run, 3, 0, &one, NULL)
           == AIR_INTERPRET_OK);
  }
  assert(vm_read_word(vm, counter) == (uint64_t)THREADS * ITERS);
  air_vm_free(vm);
}

/* ---- multi-threaded JIT publication and blocking-object pruning ------ */

typedef struct { unsigned compiles, frees; } MtJitCtx;
static unsigned mt_compiled_calls;

static AirInterpretStatus mt_compiled_entry(AirBcVm *vm, const uint64_t *args,
                                            size_t argc, uint64_t *result) {
  (void)vm;
  if (argc < 1) return AIR_INTERPRET_INVALID;
  __atomic_add_fetch(&mt_compiled_calls, 1u, __ATOMIC_RELAXED);
  *result = args[0] * 5u + 2u;
  return AIR_INTERPRET_OK;
}

static AirInterpretStatus mt_jit_compile(void *ctx, const AirFunction *fn,
                                         unsigned idx, AirVmCompiledFn *entry_out,
                                         void **handle_out) {
  (void)fn; (void)idx;
  MtJitCtx *mt = ctx;
  __atomic_add_fetch(&mt->compiles, 1u, __ATOMIC_RELAXED);
  *entry_out = mt_compiled_entry;
  *handle_out = mt;
  return AIR_INTERPRET_OK;
}

static void mt_jit_release(void *ctx, void *handle) {
  (void)handle;
  MtJitCtx *mt = ctx;
  __atomic_add_fetch(&mt->frees, 1u, __ATOMIC_RELAXED);
}

static void test_threads_jit(void) {
  MtJitCtx mt = {0};
  mt_compiled_calls = 0;
  AirVmConfig cfg = {.mode = AIR_VM_MODE_AUTO, .hot_threshold = 1,
                     .jit_compile = mt_jit_compile, .jit_free = mt_jit_release,
                     .jit_ctx = &mt};
  AirBcVm *vm = new_vm(&cfg);
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},
    {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=1},
  };
  AirBlock b[] = {{.start=0, .end=3, .exit=AIR_RET, .result=2}};
  AirFunction fn = LIT(v, b);
  fn.argc = 1;
  unsigned idx = add_fn(vm, &fn, "hot");
  enum { JIT_THREADS = 4 };
  AirBcVm *threads[JIT_THREADS];
  uint64_t arg = 10;
  for (unsigned t = 0; t < JIT_THREADS; ++t)
    assert(air_vm_spawn(vm, idx, &arg, 1, 0, &threads[t]) == AIR_INTERPRET_OK);
  for (unsigned t = 0; t < JIT_THREADS; ++t) {
    uint64_t res = 0;
    assert(air_vm_join(threads[t], &res, NULL) == AIR_INTERPRET_OK);
    assert(res == 52); /* 10 * 5 + 2 from the compiled entry */
  }
  /* Exactly one thread won the compile; the compiled entry served all four. */
  assert(mt.compiles == 1);
  assert(mt_compiled_calls == JIT_THREADS);
  air_vm_free(vm);
  assert(mt.frees == 1);
}

#if defined(__linux__)
/* Two threads attaching to one address space adopt jit_free/jit_ctx at the
 * same time. The pair is shared state and must be published as a unit: a
 * mixed pair would later free JIT handles through the wrong allocator.
 * TSan flags the unsynchronized stores in the unfixed code. */
static AirVmShared *attach_race_shared;
static pthread_barrier_t attach_race_barrier;

static void attach_race_free_a(void *ctx, void *handle) { (void)ctx; (void)handle; }
static void attach_race_free_b(void *ctx, void *handle) { (void)ctx; (void)handle; }

static void *attach_race_worker(void *arg) {
  uintptr_t which = (uintptr_t)arg;
  AirVmConfig cfg = {0};
  cfg.jit_free = which ? attach_race_free_b : attach_race_free_a;
  cfg.jit_ctx = (void *)(uintptr_t)(which ? 0xb : 0xa);
  pthread_barrier_wait(&attach_race_barrier);
  AirInterpretStatus err = AIR_INTERPRET_INVALID;
  return air_vm_create_thread(attach_race_shared, &cfg, &err);
}

static void test_attach_jit_free_race(void) {
  for (int round = 0; round < 32; ++round) {
    AirInterpretStatus err = AIR_INTERPRET_INVALID;
    attach_race_shared = air_vm_shared_create(NULL, &err);
    assert(attach_race_shared && err == AIR_INTERPRET_OK);
    assert(pthread_barrier_init(&attach_race_barrier, NULL, 2) == 0);
    pthread_t th[2];
    assert(pthread_create(&th[0], NULL, attach_race_worker, (void *)(uintptr_t)0) == 0);
    assert(pthread_create(&th[1], NULL, attach_race_worker, (void *)(uintptr_t)1) == 0);
    AirBcVm *vms[2] = {0};
    assert(pthread_join(th[0], (void **)&vms[0]) == 0);
    assert(pthread_join(th[1], (void **)&vms[1]) == 0);
    assert(vms[0] && vms[1]);
    int pair_a = attach_race_shared->jit_free == attach_race_free_a &&
                 attach_race_shared->jit_ctx == (void *)(uintptr_t)0xa;
    int pair_b = attach_race_shared->jit_free == attach_race_free_b &&
                 attach_race_shared->jit_ctx == (void *)(uintptr_t)0xb;
    assert(pair_a || pair_b);
    air_vm_free(vms[0]);
    air_vm_free(vms[1]);
    air_vm_shared_release(attach_race_shared);
    assert(pthread_barrier_destroy(&attach_race_barrier) == 0);
  }
}
#endif

static void test_sync_prune(void) {
  AirVmConfig cfg = {.mode = AIR_VM_MODE_INTERPRET};
  AirInterpretStatus err = AIR_INTERPRET_INVALID;
  AirVmShared *sh = air_vm_shared_create(&cfg, &err);
  assert(sh && err == AIR_INTERPRET_OK);
  AirBcVm *vm = air_vm_create_thread(sh, &cfg, &err);
  assert(vm && err == AIR_INTERPRET_OK);

  unsigned lock_stub = 0, unlock_stub = 0;
  assert(air_vm_add_import_function(vm, "lock", "__air_mutex_lock", 1, 0,
                                    AIR_U64, &lock_stub) == AIR_INTERPRET_OK);
  assert(air_vm_add_import_function(vm, "unlock", "__air_mutex_unlock", 1, 0,
                                    AIR_U64, &unlock_stub) == AIR_INTERPRET_OK);
  AirCall calls[] = {
    {.is_short=1, .short_data_idx=(int)lock_stub, .nargs=1, .arg_start=0},
    {.is_short=1, .short_data_idx=(int)unlock_stub, .nargs=1, .arg_start=1},
  };
  AirCallArg call_args[] = {{.val=0}, {.val=0}};
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},
    {.op=AIR_CALL, .type=AIR_U64, .aux=1},
  };
  AirBlock b[] = {{.start=0, .end=3, .exit=AIR_RET, .result=2}};
  AirFunction fn = LIT(v, b);
  fn.argc = 1;
  fn.calls = calls;
  fn.ncalls = 2;
  fn.call_args = call_args;
  fn.ncall_args = 2;
  unsigned idx = add_fn(vm, &fn, "lock_once");
  uint64_t mtx = 0, out = 0;
  assert(air_vm_alloc(vm, 8, 8, &mtx) == AIR_INTERPRET_OK);
  assert(air_vm_exec(vm, idx, &mtx, 1, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(sh->nsync == 1);
  air_vm_free(vm);
  /* The thread's reference is dropped on exit: the object is pruned. */
  assert(sh->nsync == 0);
  air_vm_shared_release(sh);
}

/* ---- aggregate returns through imports and JIT ----------------------- */

typedef struct { unsigned calls; } AggCtx;
enum { AGG_LANE0 = 0x1122334455667788u, AGG_LANE1 = 0x99aabbccddeeff00u,
       AGG_JIT0 = 0x0123456789abcdefu, AGG_JIT1 = 0xfedcba9876543210u };

static AirInterpretStatus host_make_pair(AirBcVm *vm, void *ctx,
                                         const uint64_t *args, size_t argc,
                                         uint64_t *result) {
  AggCtx *agg = ctx;
  ++agg->calls;
  if (argc < 1) return AIR_INTERPRET_INVALID;
  uint64_t home = args[0];
  uint64_t lane0 = AGG_LANE0, lane1 = AGG_LANE1;
  AirInterpretStatus st = air_vm_write(vm, home, &lane0, 8);
  if (st != AIR_INTERPRET_OK) return st;
  st = air_vm_write(vm, home + 8, &lane1, 8);
  if (st != AIR_INTERPRET_OK) return st;
  *result = home;
  return AIR_INTERPRET_OK;
}

static unsigned sret_jit_calls;
static const AirFunction *sret_jit_target;
static AirInterpretStatus sret_jit_entry(AirBcVm *vm, const uint64_t *args,
                                         size_t argc, uint64_t *result) {
  if (argc < 1) return AIR_INTERPRET_INVALID;
  uint64_t home = args[0];
  uint64_t lane0 = AGG_JIT0, lane1 = AGG_JIT1;
  AirInterpretStatus st = air_vm_write(vm, home, &lane0, 8);
  if (st != AIR_INTERPRET_OK) return st;
  st = air_vm_write(vm, home + 8, &lane1, 8);
  if (st != AIR_INTERPRET_OK) return st;
  ++sret_jit_calls;
  *result = home;
  return AIR_INTERPRET_OK;
}

static AirInterpretStatus sret_jit_compile(void *ctx, const AirFunction *fn,
                                           unsigned idx, AirVmCompiledFn *entry_out,
                                           void **handle_out) {
  (void)ctx; (void)idx;
  /* Only the callee has the sret calling convention; the caller stays
   * interpreted so the test exercises the tiering decision per function. */
  if (fn != sret_jit_target) return AIR_INTERPRET_UNSUPPORTED;
  *entry_out = sret_jit_entry;
  *handle_out = NULL;
  return AIR_INTERPRET_OK;
}

static void test_sret_callees(void) {
  AggCtx agg = {0};
  AirBcVm *vm = new_vm(NULL);
  assert(air_vm_register_import(vm, "make_pair", host_make_pair, &agg, NULL)
         == AIR_INTERPRET_OK);
  unsigned stub = 0;
  assert(air_vm_add_import_function(vm, "make_pair_stub", "make_pair", 0, 0,
                                    AIR_U64, &stub) == AIR_INTERPRET_OK);
  uint8_t abi = AIR_ABI_INTEGER | (AIR_ABI_SSE << 2);
  AirCall import_calls[] = {{.is_short=1, .short_data_idx=(int)stub, .nargs=0,
                             .sysv_ret_abi=abi, .sysv_ret_offset=-32}};
  AirValue import_caller_v[] = {
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-32},
    {.op=AIR_LOAD, .type=AIR_U64, .a=1, .aux=8},
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-24},
    {.op=AIR_LOAD, .type=AIR_U64, .a=3, .aux=8},
    {.op=AIR_XOR, .type=AIR_U64, .a=2, .b=4},
  };
  AirBlock import_caller_b[] = {{.start=0, .end=6, .exit=AIR_RET, .result=5}};
  AirFunction import_caller = LIT(import_caller_v, import_caller_b);
  import_caller.frame_size = 32;
  import_caller.calls = import_calls;
  import_caller.ncalls = 1;
  unsigned caller = add_fn(vm, &import_caller, "sret_import");
  uint64_t out = 0;
  assert(air_vm_exec(vm, caller, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == (uint64_t)(AGG_LANE0 ^ AGG_LANE1));
  assert(agg.calls == 1);
  air_vm_free(vm);

  /* JIT callee: the compiled entry receives the result home as arg 0. The
   * interpreted body would publish different lanes, so the result proves
   * which path ran. */
  sret_jit_calls = 0;
  AirVmConfig cfg = {.mode = AIR_VM_MODE_AUTO, .hot_threshold = 1,
                     .jit_compile = sret_jit_compile};
  AirBcVm *vm2 = new_vm(&cfg);
  AirValue body_v[] = {
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-16},
    {.op=AIR_IMM, .type=AIR_U64, .imm=UINT64_C(0xdead)},
    {.op=AIR_STORE, .type=AIR_U64, .a=0, .b=1, .aux=8},
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-16},
  };
  AirBlock body_b[] = {{.start=0, .end=4, .exit=AIR_RET, .result=3}};
  AirFunction body = LIT(body_v, body_b);
  body.frame_size = 16;
  body.sysv_ret_abi = abi;
  unsigned body_idx = add_fn(vm2, &body, "sret_body");
  sret_jit_target = &body;
  AirCall jit_calls[] = {{.is_short=1, .short_data_idx=(int)body_idx, .nargs=0,
                          .sysv_ret_abi=abi, .sysv_ret_offset=-32}};
  AirValue jit_caller_v[] = {
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-32},
    {.op=AIR_LOAD, .type=AIR_U64, .a=1, .aux=8},
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-24},
    {.op=AIR_LOAD, .type=AIR_U64, .a=3, .aux=8},
    {.op=AIR_XOR, .type=AIR_U64, .a=2, .b=4},
  };
  AirBlock jit_caller_b[] = {{.start=0, .end=6, .exit=AIR_RET, .result=5}};
  AirFunction jit_caller = LIT(jit_caller_v, jit_caller_b);
  jit_caller.frame_size = 32;
  jit_caller.calls = jit_calls;
  jit_caller.ncalls = 1;
  unsigned caller2 = add_fn(vm2, &jit_caller, "sret_jit");
  AirInterpretStatus jst = air_vm_exec(vm2, caller2, NULL, 0, 0, &out, NULL);
  if (jst != AIR_INTERPRET_OK)
    fprintf(stderr, "sret jit status: %s hits=%llu\n",
            air_interpret_status_name(jst), (unsigned long long)vm2->last_jit_hits);
  assert(jst == AIR_INTERPRET_OK);
  assert(out == (uint64_t)(AGG_JIT0 ^ AGG_JIT1));
  assert(sret_jit_calls == 1);
  assert(vm2->last_jit_hits == 1);
  air_vm_free(vm2);
}

/* ---- TLS GD call records and dynamic vararg counts ------------------- */

static void test_tls_gd(void) {
  AirBcVm *vm = new_vm(NULL);
  uint64_t block = 0;
  assert(air_vm_alloc(vm, 64, 16, &block) == AIR_INTERPRET_OK);
  assert(air_vm_store_scalar(vm, block + 16, 8, 0, UINT64_C(0xcafebabe)) == AIR_INTERPRET_OK);
  assert(air_vm_map_tls(vm, 0, 16) == AIR_INTERPRET_OK);

  AirCall calls[] = {{.is_short=1, .short_data_idx=0, .nargs=0,
                      .x64_tls_gd=1, .tls_gd_data_idx=0}};
  AirValue v[] = {
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},
    {.op=AIR_LOAD, .type=AIR_U64, .a=0, .aux=8},
  };
  AirBlock b[] = {{.start=0, .end=2, .exit=AIR_RET, .result=1}};
  AirFunction fn = LIT(v, b);
  fn.calls = calls;
  fn.ncalls = 1;
  unsigned idx = add_fn(vm, &fn, "tls_gd");
  uint64_t out = 0;
  /* No FS base: the GD sequence has nowhere to resolve to. */
  assert(air_vm_exec(vm, idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_UNSUPPORTED);
  assert(air_vm_set_segment_base(vm, 0, block) == AIR_INTERPRET_OK);
  assert(air_vm_exec(vm, idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == UINT64_C(0xcafebabe));
  uint64_t tls_addr = 0;
  assert(air_vm_tls_addr(vm, 0, &tls_addr) && tls_addr == block + 16);

  /* Initial-exec and local-exec are both fs-relative accesses: IE uses the
   * mapped layout offset, LE a link-time constant. */
  AirValue ie_v[] = {{.op=AIR_SEG_LOAD, .type=AIR_U64, .aux=0, .imm=16}};
  AirBlock ie_b[] = {{.start=0, .end=1, .exit=AIR_RET, .result=0}};
  AirFunction ie = LIT(ie_v, ie_b);
  unsigned ie_idx = add_fn(vm, &ie, "tls_ie");
  assert(air_vm_exec(vm, ie_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == UINT64_C(0xcafebabe));

  AirValue le_v[] = {
    {.op=AIR_IMM, .type=AIR_U64, .imm=16},
    {.op=AIR_X64_SEG_LOAD, .type=AIR_U64, .a=0, .aux=8, .imm=0},
  };
  AirBlock le_b[] = {{.start=0, .end=2, .exit=AIR_RET, .result=1}};
  AirFunction le = LIT(le_v, le_b);
  unsigned le_idx = add_fn(vm, &le, "tls_le");
  assert(air_vm_exec(vm, le_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == UINT64_C(0xcafebabe));
  air_vm_free(vm);
}

static void test_vargc_val(void) {
  AirBcVm *vm = new_vm(NULL);
  /* probe(n, ...): return first GP vararg XOR first SSE vararg. */
  AirValue probe_v[] = {
    {.op=AIR_ARG, .type=AIR_U64},                              /* 0 */
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=(uint64_t)(int64_t)-32}, /* 1 */
    {.op=AIR_SYSV_VA_START, .type=AIR_U64, .a=1},              /* 2 */
    {.op=AIR_LOAD, .type=AIR_U32, .a=1, .aux=4},               /* 3 gp */
    {.op=AIR_IMM, .type=AIR_U64, .imm=16},                     /* 4 */
    {.op=AIR_ADD, .type=AIR_U64, .a=1, .b=4},                  /* 5 &rs */
    {.op=AIR_LOAD, .type=AIR_U64, .a=5, .aux=8},               /* 6 rs */
    {.op=AIR_ADD, .type=AIR_U64, .a=6, .b=3},                  /* 7 */
    {.op=AIR_LOAD, .type=AIR_U64, .a=7, .aux=8},               /* 8 gp arg */
    {.op=AIR_IMM, .type=AIR_U64, .imm=4},                      /* 9 */
    {.op=AIR_ADD, .type=AIR_U64, .a=1, .b=9},                  /* 10 &fp */
    {.op=AIR_LOAD, .type=AIR_U32, .a=10, .aux=4},              /* 11 fp */
    {.op=AIR_LOAD, .type=AIR_U64, .a=5, .aux=8},               /* 12 rs */
    {.op=AIR_ADD, .type=AIR_U64, .a=12, .b=11},                /* 13 */
    {.op=AIR_LOAD, .type=AIR_U64, .a=13, .aux=8},              /* 14 sse arg */
    {.op=AIR_XOR, .type=AIR_U64, .a=8, .b=14},                 /* 15 */
  };
  AirBlock probe_b[] = {{.start=0, .end=16, .exit=AIR_RET, .result=15}};
  AirFunction probe = LIT(probe_v, probe_b);
  probe.argc = 1;
  probe.is_vararg = 1;
  probe.frame_size = 32;
  unsigned probe_idx = add_fn(vm, &probe, "vargc_probe");

  AirValue caller_v[] = {
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},   /* 0 n */
    {.op=AIR_IMM, .type=AIR_U64, .imm=11},  /* 1 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=33},  /* 2 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=2},   /* 3 hidden count */
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},  /* 4 */
  };
  AirBlock caller_b[] = {{.start=0, .end=5, .exit=AIR_RET, .result=4}};
  AirCallArg caller_args[] = {{.val=0}, {.val=1}, {.val=2, .is_f64=1}};
  AirFunction caller = LIT(caller_v, caller_b);
  AirCall plain[] = {{.is_short=1, .short_data_idx=(int)probe_idx,
                      .nargs=3, .is_vararg=1, .arg_start=0}};
  caller.calls = plain;
  caller.ncalls = 1;
  caller.call_args = caller_args;
  caller.ncall_args = 3;
  unsigned caller_idx = add_fn(vm, &caller, "vargc_plain");
  uint64_t out = 0;
  assert(air_vm_exec(vm, caller_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == (11u ^ 33u));

  /* Same call carrying the dynamic vararg count: no change to the result,
   * because the count is metadata (AL/AH are not modeled). */
  plain[0].has_vargc_val = 1;
  plain[0].vargc_val = 3;
  assert(air_vm_exec(vm, caller_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == (11u ^ 33u));

  /* A count operand outside its block is rejected. */
  plain[0].vargc_val = 99;
  assert(air_vm_exec(vm, caller_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_INVALID);
  air_vm_free(vm);
}

/* ---- bounded raw asm and absolute host addresses --------------------- */

static void test_raw_and_abs(void) {
  AirBcVm *vm = new_vm(NULL);
  uint64_t block = 0;
  assert(air_vm_alloc(vm, 32, 16, &block) == AIR_INTERPRET_OK);
  assert(air_vm_map_data(vm, 0, block) == AIR_INTERPRET_OK);

  /* Absolute address via a mapped symbol index. */
  AirValue abs_v[] = {
    {.op=AIR_X64_ABS_ADDR32, .type=AIR_U64, .aux=0, .imm=8},
  };
  AirBlock abs_b[] = {{.start=0, .end=1, .exit=AIR_RET, .result=0}};
  AirFunction abs_fn = LIT(abs_v, abs_b);
  unsigned abs_idx = add_fn(vm, &abs_fn, "abs_addr");
  uint64_t out = 0;
  assert(air_vm_exec(vm, abs_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == block + 8);

  /* I64 results sign-extend the relocated 32-bit immediate. */
  AirValue sext_v[] = {
    {.op=AIR_X64_ABS_ADDR32, .type=AIR_I64, .aux=0, .imm=(uint64_t)(int64_t)0x7ffff000},
  };
  AirBlock sext_b[] = {{.start=0, .end=1, .exit=AIR_RET, .result=0}};
  AirFunction sext_fn = LIT(sext_v, sext_b);
  unsigned sext_idx = add_fn(vm, &sext_fn, "abs_sext");
  assert(air_vm_exec(vm, sext_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == (uint64_t)(int64_t)(int32_t)(uint32_t)(block + 0x7ffff000u));

  /* An unmapped symbol is an explicit gap, never a host address. */
  AirValue miss_v[] = {
    {.op=AIR_X64_ABS_ADDR32, .type=AIR_U64, .aux=3, .imm=0},
  };
  AirBlock miss_b[] = {{.start=0, .end=1, .exit=AIR_RET, .result=0}};
  AirFunction miss_fn = LIT(miss_v, miss_b);
  unsigned miss_idx = add_fn(vm, &miss_fn, "abs_missing");
  assert(air_vm_exec(vm, miss_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_UNSUPPORTED);

  /* Compiler-owned fence fragments execute; raw host bytes never do. */
  AirRawAsm fences[] = {{.x64_fragment=AIR_X64_FRAGMENT_THREAD_FENCE}};
  AirValue fence_v[] = {
    {.op=AIR_RAW_ASM, .type=AIR_U64, .aux=0},
    {.op=AIR_IMM, .type=AIR_U64, .imm=5},
  };
  AirBlock fence_b[] = {{.start=0, .end=2, .exit=AIR_RET, .result=1}};
  AirFunction fence_fn = LIT(fence_v, fence_b);
  fence_fn.asms = fences;
  fence_fn.nasms = 1;
  unsigned fence_idx = add_fn(vm, &fence_fn, "fence_fragment");
  assert(air_vm_exec(vm, fence_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 5);

  static const uint8_t nop = 0x90;
  AirRawAsm bytes[] = {{.bytes=&nop, .len=1}};
  AirValue raw_v[] = {{.op=AIR_RAW_ASM, .type=AIR_U64, .aux=0}};
  AirBlock raw_b[] = {{.start=0, .end=1, .exit=AIR_TRAP}};
  AirFunction raw_fn = LIT(raw_v, raw_b);
  raw_fn.asms = bytes;
  raw_fn.nasms = 1;
  unsigned raw_idx = add_fn(vm, &raw_fn, "raw_bytes");
  assert(air_vm_exec(vm, raw_idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_UNSUPPORTED);
  assert(strstr(air_vm_diagnostic(vm), "host machine code") != NULL);
  air_vm_free(vm);
}

/* ---- bounded wasm coroutine yield ------------------------------------ */

static unsigned yield_calls;
static uint64_t yield_self, yield_next;

static AirInterpretStatus host_yield(AirBcVm *vm, void *ctx, const uint64_t *args,
                                     size_t argc, uint64_t *result) {
  (void)vm; (void)ctx;
  ++yield_calls;
  if (argc >= 2) { yield_self = args[0]; yield_next = args[1]; }
  *result = 0;
  return AIR_INTERPRET_OK;
}

static void test_wasm_yield(void) {
  AirBcVm *vm = new_vm(NULL);
  AirValue v[] = {
    {.op=AIR_IMM, .type=AIR_U64, .imm=3},
    {.op=AIR_IMM, .type=AIR_U64, .imm=4},
    {.op=AIR_WASM_AOT_YIELD, .type=AIR_I64, .a=0, .b=1},
    {.op=AIR_IMM, .type=AIR_U64, .imm=7},
  };
  AirBlock b[] = {{.start=0, .end=4, .exit=AIR_RET, .result=3}};
  AirFunction fn = LIT(v, b);
  unsigned idx = add_fn(vm, &fn, "yield");
  uint64_t out = 0;
  /* No import: a bounded cooperative host yield, resume with next task. */
  assert(air_vm_exec(vm, idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 7);
  assert(air_vm_register_import(vm, "__aiwn_yield", host_yield, NULL, NULL)
         == AIR_INTERPRET_OK);
  assert(air_vm_exec(vm, idx, NULL, 0, 0, &out, NULL) == AIR_INTERPRET_OK);
  assert(out == 7);
  assert(yield_calls == 1 && yield_self == 3 && yield_next == 4);
  air_vm_free(vm);
}

/* ---- VM vs native timing on an admitted profile-1 replay ------------ */

static int read_whole_file(const char *path, uint8_t **bytes, size_t *size);

static double now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
static void *bench_native_code;
static size_t bench_native_size;

static AirInterpretStatus bench_compiled_entry(AirBcVm *vm, const uint64_t *args,
                                               size_t argc, uint64_t *result) {
  (void)vm;
  if (argc != 1 || !bench_native_code) return AIR_INTERPRET_INVALID;
  typedef uint64_t (*Fn)(uint64_t);
  *result = ((Fn)bench_native_code)(args[0]);
  return AIR_INTERPRET_OK;
}

static AirInterpretStatus bench_jit_compile(void *ctx, const AirFunction *fn,
                                            unsigned idx, AirVmCompiledFn *entry_out,
                                            void **handle_out) {
  (void)ctx; (void)idx;
  AirMachineCode mc = {0};
  if (!air_compile_copy(AIR_TARGET_X64_SYSV, fn, &mc) || !mc.bytes || !mc.size)
    return AIR_INTERPRET_UNSUPPORTED;
  uint8_t *base = mmap(NULL, mc.size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (base == MAP_FAILED) { air_machine_code_dispose(&mc); return AIR_INTERPRET_NO_MEMORY; }
  memcpy(base, mc.bytes, mc.size);
  bench_native_size = mc.size;
  air_machine_code_dispose(&mc);
  if (mprotect(base, bench_native_size, PROT_READ | PROT_EXEC) != 0) {
    munmap(base, bench_native_size);
    return AIR_INTERPRET_NO_MEMORY;
  }
  bench_native_code = base;
  *entry_out = bench_compiled_entry;
  *handle_out = base;
  return AIR_INTERPRET_OK;
}

static void bench_jit_free(void *ctx, void *handle) {
  (void)ctx;
  if (handle) munmap(handle, bench_native_size);
}
#endif

static int bench_bc(const char *path, unsigned iters, uint64_t arg) {
  uint8_t *bytes = NULL;
  size_t size = 0;
  if (!read_whole_file(path, &bytes, &size)) return 1;
  AirBytecodeError berr = {0};
  AirBytecodeProgram *prog = air_bytecode_decode(bytes, size, &berr);
  free(bytes);
  if (!prog) {
    fprintf(stderr, "bench-bc: %s\n", berr.message ? berr.message : "invalid AIRBC");
    return 1;
  }
  const AirFunction *fn = air_bytecode_function(prog);
  if (!fn || fn->argc != 1) {
    fputs("bench-bc: expected a profile-1 function with one argument\n", stderr);
    air_bytecode_program_free(prog);
    return 1;
  }
  if (!iters) iters = 100000;
  AirInterpretStatus err = AIR_INTERPRET_INVALID;
  uint64_t vm_res = 0, jit_res = 0;
  int ok = 1;

  AirVmConfig interp_cfg = {.mode = AIR_VM_MODE_INTERPRET};
  AirBcVm *interp = air_vm_create(&interp_cfg, &err);
  unsigned ii = 0;
  if (!interp || air_vm_add_function(interp, fn, "bench", NULL, AIR_U64, &ii)
                  != AIR_INTERPRET_OK) ok = 0;
  double t0 = now_ns();
  for (unsigned i = 0; ok && i < iters; ++i)
    if (air_vm_exec(interp, ii, &arg, 1, 0, &vm_res, NULL) != AIR_INTERPRET_OK) ok = 0;
  double t1 = now_ns();

#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
  AirVmConfig jit_cfg = {.mode = AIR_VM_MODE_AUTO, .hot_threshold = 1,
                         .jit_compile = bench_jit_compile,
                         .jit_free = bench_jit_free};
  AirBcVm *jit = air_vm_create(&jit_cfg, &err);
  unsigned ji = 0;
  if (!jit || air_vm_add_function(jit, fn, "bench", NULL, AIR_U64, &ji)
               != AIR_INTERPRET_OK) ok = 0;
  if (ok && air_vm_exec(jit, ji, &arg, 1, 0, &jit_res, NULL) != AIR_INTERPRET_OK)
    ok = 0; /* warm-up compiles once */
  double t2 = now_ns();
  for (unsigned i = 0; ok && i < iters; ++i)
    if (air_vm_exec(jit, ji, &arg, 1, 0, &jit_res, NULL) != AIR_INTERPRET_OK) ok = 0;
  double t3 = now_ns();
  ok = ok && vm_res == jit_res;
  double interp_ns = (t1 - t0) / (double)iters;
  double native_ns = (t3 - t2) / (double)iters;
  printf("BENCH_BC iters=%u vm_interp_ns=%.1f vm_native_ns=%.1f ratio=%.2f "
         "result=%llu native_path=jit ok=%d\n",
         iters, interp_ns, native_ns, native_ns > 0.0 ? interp_ns / native_ns : 0.0,
         (unsigned long long)vm_res, ok);
  air_vm_free(jit);
#else
  printf("BENCH_BC iters=%u vm_interp_ns=%.1f native_path=unsupported ok=%d\n",
         iters, (t1 - t0) / (double)iters, ok);
#endif
  air_vm_free(interp);
  air_bytecode_program_free(prog);
  return ok ? 0 : 1;
}

/* ---- contention stress: many threads, blocking import, shared heap ---- */

static AirInterpretStatus host_alloc(AirBcVm *vm, void *ctx, const uint64_t *args,
                                     size_t argc, uint64_t *result) {
  (void)ctx;
  if (argc < 1) return AIR_INTERPRET_INVALID;
  uint64_t addr = 0;
  AirInterpretStatus st = air_vm_alloc(vm, (size_t)args[0], 8, &addr);
  if (st != AIR_INTERPRET_OK) return st;
  *result = addr;
  return AIR_INTERPRET_OK;
}

static AirInterpretStatus host_free(AirBcVm *vm, void *ctx, const uint64_t *args,
                                    size_t argc, uint64_t *result) {
  (void)ctx;
  *result = 0;
  if (argc < 1) return AIR_INTERPRET_INVALID;
  return air_vm_free_mem(vm, args[0]);
}

static void test_thread_stress(void) {
  AirInterpretStatus err = AIR_INTERPRET_INVALID;
  AirVmConfig cfg = {.mode = AIR_VM_MODE_INTERPRET};
  AirVmShared *sh = air_vm_shared_create(&cfg, &err);
  assert(sh && err == AIR_INTERPRET_OK);
  AirBcVm *vm = air_vm_create_thread(sh, &cfg, &err);
  assert(vm && err == AIR_INTERPRET_OK);
  air_vm_shared_release(sh); /* the thread handle keeps the space alive */

  assert(air_vm_register_import(vm, "__test_alloc", host_alloc, NULL, NULL)
         == AIR_INTERPRET_OK);
  assert(air_vm_register_import(vm, "__test_free", host_free, NULL, NULL)
         == AIR_INTERPRET_OK);
  unsigned lock_stub = 0, unlock_stub = 0, alloc_stub = 0, free_stub = 0;
  assert(air_vm_add_import_function(vm, "lock", "__air_mutex_lock", 1, 0,
                                    AIR_U64, &lock_stub) == AIR_INTERPRET_OK);
  assert(air_vm_add_import_function(vm, "unlock", "__air_mutex_unlock", 1, 0,
                                    AIR_U64, &unlock_stub) == AIR_INTERPRET_OK);
  assert(air_vm_add_import_function(vm, "alloc", "__test_alloc", 1, 0,
                                    AIR_U64, &alloc_stub) == AIR_INTERPRET_OK);
  assert(air_vm_add_import_function(vm, "free", "__test_free", 1, 0,
                                    AIR_U64, &free_stub) == AIR_INTERPRET_OK);

  AirCall calls[] = {
    {.is_short=1, .short_data_idx=(int)lock_stub, .nargs=1, .arg_start=0},
    {.is_short=1, .short_data_idx=(int)alloc_stub, .nargs=1, .arg_start=1},
    {.is_short=1, .short_data_idx=(int)free_stub, .nargs=1, .arg_start=2},
    {.is_short=1, .short_data_idx=(int)unlock_stub, .nargs=1, .arg_start=3},
  };
  AirCallArg call_args[] = {{.val=7}, {.val=9}, {.val=10}, {.val=20}};
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64},                          /* 0 mtx */
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},                  /* 1 counter */
    {.op=AIR_ARG, .type=AIR_U64, .imm=2},                  /* 2 iters */
    {.op=AIR_VSET, .type=AIR_U64, .a=2, .imm=0},           /* 3 */
    {.op=AIR_VGET, .type=AIR_U64, .imm=0},                 /* 4 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=0},                  /* 5 */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=4, .b=5, .aux=AIR_CC_EQ}, /* 6 */
    {.op=AIR_ARG, .type=AIR_U64},                          /* 7 mtx again */
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},                 /* 8 lock */
    {.op=AIR_IMM, .type=AIR_U64, .imm=32},                 /* 9 */
    {.op=AIR_CALL, .type=AIR_U64, .aux=1},                 /* 10 alloc */
    {.op=AIR_IMM, .type=AIR_U64, .imm=7},                  /* 11 */
    {.op=AIR_STORE, .type=AIR_U64, .a=10, .b=11, .aux=8},  /* 12 */
    {.op=AIR_CALL, .type=AIR_U64, .aux=2},                 /* 13 free */
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},                  /* 14 counter again */
    {.op=AIR_LOAD, .type=AIR_U64, .a=14, .aux=8},          /* 15 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},                  /* 16 */
    {.op=AIR_ADD, .type=AIR_U64, .a=15, .b=16},            /* 17 */
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},                  /* 18 counter again */
    {.op=AIR_STORE, .type=AIR_U64, .a=18, .b=17, .aux=8},  /* 19 */
    {.op=AIR_ARG, .type=AIR_U64},                          /* 20 mtx again */
    {.op=AIR_CALL, .type=AIR_U64, .aux=3},                 /* 21 unlock */
    {.op=AIR_VGET, .type=AIR_U64, .imm=0},                 /* 22 */
    {.op=AIR_SUB, .type=AIR_U64, .a=22, .b=16},            /* 23 */
    {.op=AIR_VSET, .type=AIR_U64, .a=23, .imm=0},          /* 24 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=99},                 /* 25 */
  };
  AirVar slots[] = {{.type=AIR_U64}};
  AirBlock blocks[] = {
    {.start=0, .end=4, .exit=AIR_JMP, .target=1},
    {.start=4, .end=7, .exit=AIR_JNZ, .result=6, .target=3},
    {.start=7, .end=25, .exit=AIR_JMP, .target=1},
    {.start=25, .end=26, .exit=AIR_RET, .result=25},
  };
  AirFunction worker = LIT(v, blocks);
  worker.argc = 3;
  worker.vars = slots;
  worker.nvars = 1;
  worker.calls = calls;
  worker.ncalls = 4;
  worker.call_args = call_args;
  worker.ncall_args = 4;
  unsigned widx = add_fn(vm, &worker, "stress_worker");

  uint64_t mtx = 0, counter = 0;
  assert(air_vm_alloc(vm, 8, 8, &mtx) == AIR_INTERPRET_OK);
  assert(air_vm_alloc(vm, 8, 8, &counter) == AIR_INTERPRET_OK);
  enum { STRESS_THREADS = 12, STRESS_ITERS = 300 };
  uint64_t run_args[3] = {mtx, counter, STRESS_ITERS};
  AirBcVm *threads[STRESS_THREADS];
  for (unsigned t = 0; t < STRESS_THREADS; ++t)
    assert(air_vm_spawn(vm, widx, run_args, 3, 0, &threads[t]) == AIR_INTERPRET_OK);
  for (unsigned t = 0; t < STRESS_THREADS; ++t) {
    uint64_t ignored = 0;
    AirInterpretStatus js = air_vm_join(threads[t], &ignored, NULL);
    assert(js == AIR_INTERPRET_OK);
  }
  assert(vm_read_word(vm, counter) == (uint64_t)STRESS_THREADS * STRESS_ITERS);
  /* Every blocking object the workers used was pruned when they exited. */
  assert(vm->shared->nsync == 0);
  assert(air_vm_thread_count(vm) == 1);
  air_vm_free(vm);
}

/* ---- CLI bundle fixture --------------------------------------------- */

static int emit_bundle(const char *path) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_MUL, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},
    {.op=AIR_ADD, .type=AIR_U64, .a=2, .b=3},
  };
  AirBlock b[] = {{.start=0, .end=5, .exit=AIR_RET, .result=4}};
  AirFunction fn = LIT(v, b);
  fn.argc = 2;
  AirType args[] = {AIR_U64, AIR_U64};
  AirScalarBundleFn desc = {.function=&fn, .arg_types=args, .ret_type=AIR_U64};
  AirInterpretStatus st = AIR_INTERPRET_INVALID;
  AirScalarBundle *bundle = air_scalar_bundle_create(&desc, 1, &st);
  assert(bundle && st == AIR_INTERPRET_OK);
  AirBytecodeBuffer enc = {0};
  AirBytecodeError err = {0};
  assert(air_bytecode_bundle_encode(bundle, &enc, &err) == AIR_BYTECODE_OK);
  FILE *f = fopen(path, "wb");
  if (!f) { perror(path); air_bytecode_buffer_dispose(&enc); air_scalar_bundle_free(bundle); return 1; }
  int ok = fwrite(enc.bytes, 1, enc.size, f) == enc.size && fclose(f) == 0;
  air_bytecode_buffer_dispose(&enc);
  air_scalar_bundle_free(bundle);
  return ok ? 0 : 1;
}


/* ---- AIR text smoke (merged from the upstream standalone fixture) ---- */

static AirFunction *parse_text(const char *src, AirTextProgram **keep) {
  *keep = air_text_parse(src, strlen(src), NULL);
  return *keep ? air_text_function(*keep) : NULL;
}

static AirInterpretStatus host_add(AirBcVm *vm, void *ctx, const uint64_t *args,
                                   size_t argc, uint64_t *result) {
  (void)vm;
  if (argc != 2) return AIR_INTERPRET_HOST_ERROR;
  *result = args[0] + args[1] + *(const uint64_t *)ctx;
  return AIR_INTERPRET_OK;
}

static void test_air_text_smoke(void) {
  AirInterpretStatus e = AIR_INTERPRET_OK;
  AirBcVm *vm = new_vm(NULL);
  AirTextProgram *tp_add = NULL, *tp_div = NULL;
  AirFunction *add = parse_text(
      "air 3.1\nfn add u64 u64 u64\nblock 0\n"
      "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
      "2 = add u64 0 1 0 0 0\nret 2\n", &tp_add);
  AirFunction *div = parse_text(
      "air 3.1\nfn div i64 i64 i64\nblock 0\n"
      "0 = arg i64 0 0 0 0 0\n1 = arg i64 0 0 0 0 1\n"
      "2 = sdiv i64 0 1 0 0 0\nret 2\n", &tp_div);
  assert(add && div);
  AirType add_args[2] = {AIR_U64, AIR_U64};
  unsigned add_idx = 0;
  assert(air_vm_add_function(vm, add, "add", add_args, AIR_U64, &add_idx) == AIR_INTERPRET_OK);
  AirType div_args[2] = {AIR_I64, AIR_I64};
  unsigned div_idx = 0;
  assert(air_vm_add_function(vm, div, "div", div_args, AIR_I64, &div_idx) == AIR_INTERPRET_OK);
  assert(air_vm_find_function(vm, "add") == (int)add_idx);
  assert(air_vm_find_function(vm, "nope") == -1);
  uint64_t args[2] = {40, 2}, result = 0;
  assert(air_vm_exec(vm, add_idx, args, 2, 0, &result, NULL) == AIR_INTERPRET_OK);
  assert(result == 42);
  assert(air_vm_exec(vm, 9999, args, 2, 0, &result, NULL) != AIR_INTERPRET_OK);
  struct { int64_t a, b, want; AirInterpretStatus status; } divs[] = {
    {7, 2, 3, AIR_INTERPRET_OK}, {-9, 4, -2, AIR_INTERPRET_OK},
    {1, 0, 0, AIR_INTERPRET_DIV_BY_ZERO}, {INT64_MIN, -1, INT64_MIN, AIR_INTERPRET_OK},
  };
  for (unsigned i = 0; i < AIR_ARRAY_COUNT(divs); ++i) {
    uint64_t in[2] = {(uint64_t)divs[i].a, (uint64_t)divs[i].b}, out = 0;
    assert(air_vm_exec(vm, div_idx, in, 2, 0, &out, NULL) == divs[i].status);
    if (divs[i].status == AIR_INTERPRET_OK) assert((int64_t)out == divs[i].want);
  }

  /* Guest heap: allocate, write, read back, bounds-check, free. */
  uint64_t g = 0;
  assert(air_vm_alloc(vm, 16, 8, &g) == AIR_INTERPRET_OK && g >= 16);
  assert(air_vm_write(vm, g, "hello", 6) == AIR_INTERPRET_OK);
  char buf[6] = {0};
  assert(air_vm_read(vm, g, buf, 6) == AIR_INTERPRET_OK);
  assert(!strcmp(buf, "hello"));
  assert(air_vm_read(vm, vm->mem_size - 1, buf, 6) == AIR_INTERPRET_MEMORY_BOUNDS);
  uint64_t scalar = 0;
  assert(air_vm_store_scalar(vm, g, 8, 0, 0x1122334455667788ULL) == AIR_INTERPRET_OK);
  assert(air_vm_load_scalar(vm, g, 8, 0, 0, &scalar) == AIR_INTERPRET_OK);
  assert(scalar == 0x1122334455667788ULL);
  assert(air_vm_free_mem(vm, g) == AIR_INTERPRET_OK);
  assert(air_vm_free_mem(vm, 8) != AIR_INTERPRET_OK); /* double free / bad header */

  /* Host FFI import registration and dispatch. */
  uint64_t bias = 100;
  unsigned imp = 0;
  assert(air_vm_register_import(vm, "host_add", host_add, &bias, &imp) == AIR_INTERPRET_OK);
  assert(air_vm_find_import(vm, "host_add") == (int)imp);
  uint64_t in2[2] = {2, 3}, out = 0;
  assert(air_vm_call_import(vm, imp, in2, 2, &out) == AIR_INTERPRET_OK);
  assert(out == 105);

  /* Posit host kernels agree with the AIR posit library. */
  assert(air_vm_posit32_add(0x40000000u, 0x40000000u) == air_posit32_add(0x40000000u, 0x40000000u));
  assert(air_vm_posit64_mul(0x4000000000000000ULL, 0x4000000000000000ULL) ==
        air_posit64_mul(0x4000000000000000ULL, 0x4000000000000000ULL));

  /* Fuel exhaustion is distinguished from a trap. */
  uint64_t used = 0;
  AirInterpretStatus fuel = air_vm_exec(vm, add_idx, args, 2, 1, &result, &used);
  assert(fuel == AIR_INTERPRET_OK || fuel == AIR_INTERPRET_FUEL_EXHAUSTED);

  assert(air_vm_host_supports_jit() == 0 || air_vm_host_supports_jit() == 1);

  /* Frame buffers are recycled per depth: a later call must not observe the
   * previous activation's slots, must still grow its scratch area, and must
   * return the same result when executed repeatedly. */
  AirVar vars1[] = {{.type = AIR_U64}};
  AirValue writer_v[] = {
    {.op = AIR_IMM, .type = AIR_U64, .imm = 42},
    {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 7},
  };
  AirBlock writer_b[] = {{.start = 0, .end = 3, .exit = AIR_RET, .result = 2}};
  AirFunction writer = {.v = writer_v, .nv = 3, .block = writer_b, .nb = 1,
                        .vars = vars1, .nvars = 1};
  AirValue reader_v[] = {{.op = AIR_VGET, .type = AIR_U64, .imm = 0}};
  AirBlock reader_b[] = {{.start = 0, .end = 1, .exit = AIR_RET, .result = 0}};
  AirFunction reader = {.v = reader_v, .nv = 1, .block = reader_b, .nb = 1,
                        .vars = vars1, .nvars = 1};
  unsigned writer_idx = 0, reader_idx = 0;
  assert(air_vm_add_function(vm, &writer, "writer", NULL, AIR_U64, &writer_idx) == AIR_INTERPRET_OK);
  assert(air_vm_add_function(vm, &reader, "reader", NULL, AIR_U64, &reader_idx) == AIR_INTERPRET_OK);
  uint64_t out7 = 0;
  assert(air_vm_exec(vm, writer_idx, NULL, 0, 0, &out7, NULL) == AIR_INTERPRET_OK && out7 == 7);
  assert(air_vm_exec(vm, reader_idx, NULL, 0, 0, &out7, NULL) == AIR_INTERPRET_UNINITIALIZED);

  /* A 40-value block after a 1-value block forces scratch growth in place. */
  AirValue wide_v[40];
  for (unsigned i = 0; i < 40; ++i)
    wide_v[i] = (AirValue){.op = i ? AIR_COPY : AIR_IMM, .type = AIR_U64,
                          .a = i ? i - 1 : 0, .imm = i ? 0 : 1234};
  AirBlock wide_b[] = {{.start = 0, .end = 40, .exit = AIR_RET, .result = 39}};
  AirFunction wide = {.v = wide_v, .nv = 40, .block = wide_b, .nb = 1};
  unsigned wide_idx = 0;
  assert(air_vm_add_function(vm, &wide, "wide", NULL, AIR_U64, &wide_idx) == AIR_INTERPRET_OK);
  uint64_t wide_out = 0;
  assert(air_vm_exec(vm, wide_idx, NULL, 0, 0, &wide_out, NULL) == AIR_INTERPRET_OK);
  assert(wide_out == 1234);
  assert(air_vm_exec(vm, reader_idx, NULL, 0, 0, &out7, NULL) == AIR_INTERPRET_UNINITIALIZED);
  assert(air_vm_exec(vm, writer_idx, NULL, 0, 0, &out7, NULL) == AIR_INTERPRET_OK && out7 == 7);
  assert(air_vm_exec(vm, writer_idx, NULL, 0, 0, &out7, NULL) == AIR_INTERPRET_OK && out7 == 7);

  /* Recycle an argument buffer between callees with different arities. */
  AirValue sum_v[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
    {.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = 1},
    {.op = AIR_ADD, .type = AIR_U64, .a = 3, .b = 2},
  };
  AirBlock sum_b[] = {{.start = 0, .end = 5, .exit = AIR_RET, .result = 4}};
  AirFunction sum = {.v = sum_v, .nv = 5, .block = sum_b, .nb = 1, .argc = 3};
  unsigned sum_idx = 0;
  AirType sum_args[3] = {AIR_U64, AIR_U64, AIR_U64};
  assert(air_vm_add_function(vm, &sum, "sum", sum_args, AIR_U64, &sum_idx) == AIR_INTERPRET_OK);
  uint64_t sum_in[3] = {1, 2, 3}, sum_out = 0;
  assert(air_vm_exec(vm, sum_idx, sum_in, 3, 0, &sum_out, NULL) == AIR_INTERPRET_OK && sum_out == 6);
  assert(air_vm_exec(vm, writer_idx, NULL, 0, 0, &out7, NULL) == AIR_INTERPRET_OK && out7 == 7);

  air_vm_free(vm);
  air_text_free(tp_add);
  air_text_free(tp_div);
}

static int cmp_block(const void *pa, const void *pb) {
  const uint64_t *a = pa, *b = pb;
  return (*a > *b) - (*a < *b);
}

typedef struct { uint64_t addr; size_t size; } HeapBlock;

/* Address-ordered comparison for the overlap check. */
static int cmp_pair(const void *pa, const void *pb) {
  const HeapBlock *a = pa, *b = pb;
  return (a->addr > b->addr) - (a->addr < b->addr);
}
/* Addresses are unique among live guest blocks; stability is irrelevant. */
static inline int heap_block_less(HeapBlock a, HeapBlock b) { return cmp_pair(&a, &b) < 0; }
AIR_DEFINE_SORT(heap_block_sort, HeapBlock, heap_block_less)

static void stamp_block(AirBcVm *vm, uint64_t base, size_t n, unsigned seed) {
  for (size_t k = 0; k < n; ++k)
    assert(air_vm_store_scalar(vm, base + k, 1, 0, (uint64_t)(seed * 131u + k) & 0xffu)
           == AIR_INTERPRET_OK);
}
static void check_block(AirBcVm *vm, uint64_t base, size_t n, unsigned seed) {
  for (size_t k = 0; k < n; ++k) {
    uint64_t got = 0;
    assert(air_vm_load_scalar(vm, base + k, 1, 0, 0, &got) == AIR_INTERPRET_OK);
    assert(got == ((uint64_t)(seed * 131u + k) & 0xffu));
  }
}

/* Guest heap: free-list reuse, coalescing, alignment, double-free rejection
 * and exhaustion recovery over many mixed-size blocks. */
static void test_guest_heap(void) {
  AirBcVm *vm = new_vm(NULL);
  enum { N = 400, EXTRA = 200 };
  HeapBlock blocks[N];
  for (unsigned i = 0; i < N; ++i) {
    size_t align = (i % 3 == 0) ? 64 : 8;
    blocks[i].size = 8 + (i * 37u) % 200u;
    assert(air_vm_alloc(vm, blocks[i].size, align, &blocks[i].addr) == AIR_INTERPRET_OK);
    assert(blocks[i].addr % align == 0);
    stamp_block(vm, blocks[i].addr, blocks[i].size, i);
  }
  /* Payloads never overlap: sort by address and require gaps. */
  HeapBlock order[N];
  memcpy(order, blocks, sizeof order);
  heap_block_sort(order, N);
  for (unsigned i = 1; i < N; ++i)
    assert(order[i - 1].addr + order[i - 1].size <= order[i].addr);

  /* Free every third block, then allocate more: reused memory must not
   * corrupt the surviving blocks. */
  for (unsigned i = 0; i < N; i += 3) {
    assert(air_vm_free_mem(vm, blocks[i].addr) == AIR_INTERPRET_OK);
    blocks[i].size = 0;
  }
  uint64_t extra[EXTRA];
  for (unsigned i = 0; i < EXTRA; ++i) {
    assert(air_vm_alloc(vm, 8 + (i * 53u) % 96u, 8, &extra[i]) == AIR_INTERPRET_OK);
    stamp_block(vm, extra[i], 8 + (i * 53u) % 96u, 1000u + i);
  }
  for (unsigned i = 0; i < N; ++i)
    if (blocks[i].size) check_block(vm, blocks[i].addr, blocks[i].size, i);
  for (unsigned i = 0; i < EXTRA; ++i)
    check_block(vm, extra[i], 8 + (i * 53u) % 96u, 1000u + i);

  /* Double free is rejected instead of corrupting the free list. */
  assert(air_vm_free_mem(vm, extra[0]) == AIR_INTERPRET_OK);
  assert(air_vm_free_mem(vm, extra[0]) == AIR_INTERPRET_INVALID);

  /* Free everything; the coalesced free space must satisfy a large,
   * highly aligned request. */
  for (unsigned i = 0; i < N; ++i)
    if (blocks[i].size) assert(air_vm_free_mem(vm, blocks[i].addr) == AIR_INTERPRET_OK);
  for (unsigned i = 1; i < EXTRA; ++i)
    assert(air_vm_free_mem(vm, extra[i]) == AIR_INTERPRET_OK);
  uint64_t big = 0;
  assert(air_vm_alloc(vm, 1u << 20, 4096, &big) == AIR_INTERPRET_OK);
  assert(big % 4096 == 0);
  stamp_block(vm, big, 4096, 77);
  check_block(vm, big, 4096, 77);

  /* Exhaustion, then recovery after freeing one block. */
  enum { HUGE = 1u << 20 };
  uint64_t holds[64];
  unsigned held = 0;
  while (held < 64) {
    uint64_t a = 0;
    AirInterpretStatus st = air_vm_alloc(vm, HUGE, 8, &a);
    if (st == AIR_INTERPRET_NO_MEMORY) break;
    assert(st == AIR_INTERPRET_OK);
    holds[held++] = a;
  }
  assert(held > 0 && held < 64);
  assert(air_vm_free_mem(vm, holds[0]) == AIR_INTERPRET_OK);
  uint64_t again = 0;
  assert(air_vm_alloc(vm, HUGE, 8, &again) == AIR_INTERPRET_OK);
  for (unsigned i = 1; i < held; ++i) assert(air_vm_free_mem(vm, holds[i]) == AIR_INTERPRET_OK);
  air_vm_free(vm);
}

/* The guest owns every byte of linear memory, including the allocator's
 * headers, footers and free-list links. Forged metadata must be rejected
 * instead of being trusted as an offset or size. */
static void test_guest_heap_corruption(void) {
  enum { HDR = sizeof(uint32_t)*2 + sizeof(uint64_t) };
  uint64_t forged = UINT64_MAX - 4096u, bogus = 0x40000000u, none = SIZE_MAX;

  /* 1. A forged in-use size is rejected by free (no footer write outside). */
  AirBcVm *vm = new_vm(NULL);
  uint64_t a = 0;
  assert(air_vm_alloc(vm, 64, 8, &a) == AIR_INTERPRET_OK);
  memcpy(vm->mem_base + a - HDR + 8, &forged, sizeof forged);
  assert(air_vm_free_mem(vm, a) == AIR_INTERPRET_INVALID);
  air_vm_free(vm);

  /* 2. A forged free-block size is rejected by the allocator walk (no
   *    split/memset past the end of guest memory). */
  vm = new_vm(NULL);
  uint64_t b = 0;
  assert(air_vm_alloc(vm, 64, 8, &b) == AIR_INTERPRET_OK);
  assert(air_vm_free_mem(vm, b) == AIR_INTERPRET_OK);
  memcpy(vm->mem_base + b - HDR + 8, &forged, sizeof forged);
  uint64_t c = 0;
  assert(air_vm_alloc(vm, 1u << 20, 8, &c) == AIR_INTERPRET_INVALID);
  air_vm_free(vm);

  /* 3. Forged free-list links are not dereferenced. */
  vm = new_vm(NULL);
  uint64_t d = 0, e = 0;
  assert(air_vm_alloc(vm, 64, 8, &d) == AIR_INTERPRET_OK);
  assert(air_vm_alloc(vm, 64, 8, &e) == AIR_INTERPRET_OK);
  assert(air_vm_free_mem(vm, d) == AIR_INTERPRET_OK);
  memcpy(vm->mem_base + d, &bogus, sizeof bogus);       /* prev */
  memcpy(vm->mem_base + d + 8, &none, sizeof none);     /* next */
  uint64_t g = 0;
  assert(air_vm_alloc(vm, 16, 8, &g) == AIR_INTERPRET_INVALID);
  air_vm_free(vm);

  /* 4. A forged free-list cycle must be bounded, not walked forever. The
   *    links are guest-writable, so a guest can point two valid free nodes
   *    at each other; the fallback walk used to have no probe limit. */
  {
    AirVmConfig cfg = {.mem_bytes = 64 * 1024, .stack_bytes = 16 * 1024,
                       .mode = AIR_VM_MODE_INTERPRET};
    vm = new_vm(&cfg);
    uint64_t big = 0, x = 0, spacer = 0, y = 0;
    assert(air_vm_alloc(vm, 40000, 8, &big) == AIR_INTERPRET_OK);
    assert(air_vm_alloc(vm, 32, 8, &x) == AIR_INTERPRET_OK);
    assert(air_vm_alloc(vm, 32, 8, &spacer) == AIR_INTERPRET_OK);
    assert(air_vm_alloc(vm, 32, 8, &y) == AIR_INTERPRET_OK);
    assert(air_vm_free_mem(vm, x) == AIR_INTERPRET_OK);
    assert(air_vm_free_mem(vm, y) == AIR_INTERPRET_OK);
    uint64_t y_header = y - HDR; /* free-list links store header offsets */
    assert(air_vm_write(vm, x + 8, &y_header, sizeof y_header) == AIR_INTERPRET_OK);
#if defined(__linux__)
    alarm(10); /* unfixed walk never returns: fail instead of hanging CTest */
#endif
    uint64_t out = 0;
    assert(air_vm_alloc(vm, 9000, 8, &out) == AIR_INTERPRET_INVALID);
#if defined(__linux__)
    alarm(0);
#endif
    air_vm_free(vm);
  }
}

/* ---- threaded replay of a real AIRBC function ----------------------- */

static int thread_bc(const char *path, unsigned nthreads,
                     const uint64_t *args, size_t argc) {
  FILE *fp = fopen(path, "rb");
  if (!fp) { perror(path); return 1; }
  if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return 1; }
  long len = ftell(fp);
  if (len <= 0 || fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return 1; }
  uint8_t *bytes = malloc((size_t)len);
  if (!bytes) { fclose(fp); return 1; }
  size_t got = fread(bytes, 1, (size_t)len, fp);
  fclose(fp);
  AirBytecodeError berr = {0};
  AirBytecodeProgram *prog = air_bytecode_decode(bytes, got, &berr);
  free(bytes);
  if (!prog) {
    fprintf(stderr, "decode: %s\n", berr.message ? berr.message : "invalid AIRBC");
    return 1;
  }
  const AirFunction *fn = air_bytecode_guest_function(prog);
  if (!fn) {
    fputs("thread-bc: no AIR view\n", stderr);
    air_bytecode_program_free(prog);
    return 1;
  }
  if (argc != fn->argc) {
    fprintf(stderr, "thread-bc: got %zu args, function wants %u\n", argc, fn->argc);
    air_bytecode_program_free(prog);
    return 1;
  }
  if (nthreads == 0 || nthreads > 64) nthreads = 4;

  AirInterpretStatus err = AIR_INTERPRET_INVALID;
  AirVmConfig cfg = {.mode = AIR_VM_MODE_INTERPRET};
  AirBcVm *vm = air_vm_create(&cfg, &err);
  if (!vm) {
    fprintf(stderr, "thread-bc: cannot create VM: %s\n", air_interpret_status_name(err));
    air_bytecode_program_free(prog);
    return 1;
  }
  unsigned entry = 0;
  if (air_vm_add_function(vm, fn, "main", NULL, AIR_U64, &entry) != AIR_INTERPRET_OK) {
    fputs("thread-bc: cannot register function\n", stderr);
    air_vm_free(vm);
    air_bytecode_program_free(prog);
    return 1;
  }
  AirBcVm *threads[64];
  unsigned started = 0;
  int ok = 1;
  const uint64_t fuel_budget = 1000000;
  for (unsigned t = 0; t < nthreads; ++t) {
    if (air_vm_spawn(vm, entry, args, argc, fuel_budget, &threads[t]) != AIR_INTERPRET_OK) {
      ok = 0;
      break;
    }
    ++started;
  }
  uint64_t first = 0, fuel_first = 0, fuel_total = 0;
  for (unsigned t = 0; t < started; ++t) {
    uint64_t res = 0, used = 0;
    if (air_vm_join(threads[t], &res, &used) != AIR_INTERPRET_OK) ok = 0;
    if (t == 0) { first = res; fuel_first = used; }
    else if (res != first || used != fuel_first) ok = 0;
    fuel_total += used;
  }
  uint64_t interp = 0, native = 0;
  AirBytecodeRunPath run_path = AIR_BYTECODE_PATH_NONE;
  if (air_bytecode_run(prog, args, argc, 1000000, AIR_BYTECODE_INTERPRET_ONLY,
                       &interp, NULL) != AIR_INTERPRET_OK)
    ok = 0;
  if (air_bytecode_run(prog, args, argc, 1000000, AIR_BYTECODE_ALLOW_HOST_JIT,
                       &native, &run_path) != AIR_INTERPRET_OK)
    ok = 0;
  if (first != interp || first != native) ok = 0;
  printf("THREAD_BC_PASS threads=%u result=%llu interp=%llu native_path=%s "
         "fuel=%llu total_fuel=%llu ok=%d\n",
         nthreads, (unsigned long long)first, (unsigned long long)interp,
         run_path == AIR_BYTECODE_PATH_NATIVE ? "jit" : "fallback",
         (unsigned long long)fuel_first, (unsigned long long)fuel_total, ok);
  air_vm_free(vm);
  air_bytecode_program_free(prog);
  return ok ? 0 : 1;
}

/* ---- shared globals across HCRT-derived functions ------------------- */

static int read_whole_file(const char *path, uint8_t **bytes, size_t *size) {
  *bytes = NULL;
  *size = 0;
  FILE *fp = fopen(path, "rb");
  if (!fp) { perror(path); return 0; }
  if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return 0; }
  long len = ftell(fp);
  if (len <= 0 || fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return 0; }
  uint8_t *buf = malloc((size_t)len);
  if (!buf) { fclose(fp); return 0; }
  size_t got = fread(buf, 1, (size_t)len, fp);
  fclose(fp);
  if (got != (size_t)len) { free(buf); return 0; }
  *bytes = buf;
  *size = got;
  return 1;
}

/* Replay a set of HCRT-derived function images over one shared address
 * space. files[0] is the writer (u64 -> u64), files[1] the reader
 * (() -> u64), and further files are mixed global/frame functions
 * (u64 -> u64) that must also observe the stored value. */
static int shared_globals(int nfiles, char **files) {
  enum { SH_MAX = 8, SH_THREADS = 4 };
  if (nfiles < 2 || nfiles > SH_MAX) return 1;
  AirBytecodeProgram *prog[SH_MAX] = {0};
  const AirFunction *fn[SH_MAX] = {0};
  int ok = 1;
  size_t window = 0;
  for (int i = 0; i < nfiles; ++i) {
    uint8_t *bytes = NULL;
    size_t size = 0;
    if (!read_whole_file(files[i], &bytes, &size)) { ok = 0; break; }
    AirBytecodeError berr = {0};
    prog[i] = air_bytecode_decode(bytes, size, &berr);
    free(bytes);
    if (!prog[i]) {
      fprintf(stderr, "shared-globals: %s: %s\n", files[i],
              berr.message ? berr.message : "invalid AIRBC");
      ok = 0;
      break;
    }
    fn[i] = air_bytecode_guest_function(prog[i]);
    if (!fn[i]) { ok = 0; break; }
    size_t w = air_bytecode_guest_size(prog[i]);
    if (w > window) window = w;
  }
  if (ok && (fn[0]->argc != 1 || fn[1]->argc != 0)) ok = 0;
  for (int i = 2; ok && i < nfiles; ++i)
    if (fn[i]->argc != 1) ok = 0;
  if (!ok) {
    for (int i = 0; i < nfiles; ++i) air_bytecode_program_free(prog[i]);
    return 1;
  }

  AirInterpretStatus err = AIR_INTERPRET_INVALID;
  AirVmConfig cfg = {.mode = AIR_VM_MODE_INTERPRET};
  AirBcVm *vm = air_vm_create(&cfg, &err);
  ok = vm != NULL;
  unsigned idx[SH_MAX] = {0};
  for (int i = 0; ok && i < nfiles; ++i)
    if (air_vm_add_function(vm, fn[i], files[i], NULL, AIR_U64, &idx[i])
        != AIR_INTERPRET_OK) ok = 0;
  /* The HCRT global model reaches storage through pointer slots at
   * 8 + symbol*8. This fixture shares one global, so every slot points at one
   * storage cell (the runtime does the same before guest code runs). A
   * multi-global image would need the exporter's symbol mapping instead. */
  const uint64_t storage = UINT64_C(0x20000);
  for (uint64_t off = 8; ok && off + 8 <= window; off += 8) {
    uint64_t cell = storage;
    if (air_vm_write(vm, off, &cell, 8) != AIR_INTERPRET_OK) ok = 0;
  }
  uint64_t initial = 0, out = 0;
  if (ok && air_vm_exec(vm, idx[1], NULL, 0, 0, &initial, NULL) != AIR_INTERPRET_OK)
    ok = 0;

  const uint64_t value = UINT64_C(0x5a5a1234);
  AirBcVm *threads[SH_THREADS];
  uint64_t writer_fuel = 0, reader_fuel = 0, mixed_fuel = 0;
  for (unsigned t = 0; ok && t < SH_THREADS; ++t)
    if (air_vm_spawn(vm, idx[0], &value, 1, 1000000, &threads[t]) != AIR_INTERPRET_OK)
      ok = 0;
  for (unsigned t = 0; ok && t < SH_THREADS; ++t) {
    uint64_t res = 0, used = 0;
    AirInterpretStatus js = air_vm_join(threads[t], &res, &used);
    if (js != AIR_INTERPRET_OK || res != value) {
      fprintf(stderr, "writer %u: status=%s res=%llu\n", t,
              air_interpret_status_name(js), (unsigned long long)res);
      ok = 0;
    }
    if (t == 0) writer_fuel = used;
    else if (used != writer_fuel) ok = 0;
  }
  /* Mixed global/frame functions from further images, one call each. */
  for (int i = 2; ok && i < nfiles; ++i) {
    AirBcVm *th = NULL;
    uint64_t res = 0, used = 0;
    if (air_vm_spawn(vm, idx[i], &value, 1, 1000000, &th) != AIR_INTERPRET_OK ||
        air_vm_join(th, &res, &used) != AIR_INTERPRET_OK || res != value) {
      fprintf(stderr, "mixed image %d: res=%llu\n", i, (unsigned long long)res);
      ok = 0;
    } else {
      mixed_fuel += used;
    }
  }
  for (unsigned t = 0; ok && t < SH_THREADS; ++t)
    if (air_vm_spawn(vm, idx[1], NULL, 0, 1000000, &threads[t]) != AIR_INTERPRET_OK)
      ok = 0;
  for (unsigned t = 0; ok && t < SH_THREADS; ++t) {
    uint64_t res = 0, used = 0;
    AirInterpretStatus js = air_vm_join(threads[t], &res, &used);
    if (js != AIR_INTERPRET_OK || res != value) {
      fprintf(stderr, "reader %u: status=%s res=%llu\n", t,
              air_interpret_status_name(js), (unsigned long long)res);
      ok = 0;
    }
    if (t == 0) reader_fuel = used;
    else if (used != reader_fuel) ok = 0;
  }

  /* Serial oracle on a fresh address space: write, mixed images, read. */
  AirBcVm *serial_vm = air_vm_create(&cfg, &err);
  uint64_t serial = 0;
  unsigned sidx[SH_MAX] = {0};
  if (!serial_vm) {
    ok = 0;
  } else {
    for (uint64_t off = 8; off + 8 <= window; off += 8) {
      uint64_t cell = storage;
      air_vm_write(serial_vm, off, &cell, 8);
    }
    for (int i = 0; i < nfiles; ++i)
      if (air_vm_add_function(serial_vm, fn[i], files[i], NULL, AIR_U64, &sidx[i])
          != AIR_INTERPRET_OK) ok = 0;
    if (ok) {
      if (air_vm_exec(serial_vm, sidx[0], &value, 1, 0, &out, NULL) != AIR_INTERPRET_OK ||
          out != value) ok = 0;
      for (int i = 2; ok && i < nfiles; ++i)
        if (air_vm_exec(serial_vm, sidx[i], &value, 1, 0, &out, NULL)
            != AIR_INTERPRET_OK || out != value) ok = 0;
      if (ok && (air_vm_exec(serial_vm, sidx[1], NULL, 0, 0, &serial, NULL)
                 != AIR_INTERPRET_OK || serial != value)) ok = 0;
    }
  }

  printf("SHARED_GLOBALS_PASS images=%d initial=%llu value=%llu serial=%llu "
         "writer_fuel=%llu mixed_fuel=%llu reader_fuel=%llu "
         "native_path=unsupported_profile2 ok=%d\n",
         nfiles, (unsigned long long)initial, (unsigned long long)value,
         (unsigned long long)serial, (unsigned long long)writer_fuel,
         (unsigned long long)mixed_fuel, (unsigned long long)reader_fuel, ok);
  air_vm_free(serial_vm);
  air_vm_free(vm);
  for (int i = 0; i < nfiles; ++i) air_bytecode_program_free(prog[i]);
  return ok ? 0 : 1;
}

int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "--emit-bundle"))
    return emit_bundle(argv[2]);
  if (argc >= 4 && !strcmp(argv[1], "--shared-globals"))
    return shared_globals(argc - 2, &argv[2]);
  if (argc >= 5 && !strcmp(argv[1], "--bench-bc"))
    return bench_bc(argv[2], (unsigned)strtoul(argv[3], NULL, 10),
                    strtoull(argv[4], NULL, 0));
  if (argc >= 4 && !strcmp(argv[1], "--thread-bc")) {
    unsigned nthreads = (unsigned)strtoul(argv[2], NULL, 10);
    uint64_t args[64];
    size_t nargs = (size_t)(argc - 4);
    if (nargs > AIR_ARRAY_COUNT(args)) nargs = AIR_ARRAY_COUNT(args);
    for (size_t j = 0; j < nargs; ++j) args[j] = strtoull(argv[4 + j], NULL, 0);
    return thread_bc(argv[3], nthreads, args, nargs);
  }
  test_memory();
  test_atomics();
  test_posit();
  test_try_longjmp();
  test_ffi_and_jit();
  test_fuel();
  test_vget_icmp_fusion();
  test_air_text_smoke();
  test_guest_heap();
  test_guest_heap_corruption();
  test_frame_and_stack();
  test_general_program();
  test_jmpi();
  test_v128();
  test_explicit_le_lane_compare();
  test_segments();
  test_va_start();
  test_overaligned_memory_abi();
  test_stack_and_sret();
  test_pins();
  test_threads();
  test_threads_jit();
#if defined(__linux__)
  test_attach_jit_free_race();
#endif
  test_sync_prune();
  test_thread_stress();
  test_sret_callees();
  test_tls_gd();
  test_vargc_val();
  test_raw_and_abs();
  test_wasm_yield();
  test_conformance();
  puts("BC_VM_PASS: memory, atomics, posit, try/longjmp, FFI, JIT hook, fuel, "
       "AIR text, general program, jmpi, v128, segments, va_start, stack/sret, "
       "pins, threads, thread JIT, sync pruning, sret callees, TLS GD+IE+LE, vargc, bounded raw/abs, wasm yield, native conformance");
  return 0;
}
