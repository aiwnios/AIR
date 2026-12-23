/* Rematerialization of cheap spilled values in the x64 allocator.
 *
 * The feature is opt-in: AIR_X64_OPT_REMAT must be set, and the default
 * allocation path stays byte-identical. These tests pin:
 *   1. A spill slot disappears for an address constant live across a call.
 *   2. Executed code returns the same result with and without remat.
 *   3. Emitted code shrinks (no spill store, no reload).
 *   4. A function without candidates is byte-identical with the flag on.
 */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/block_ir.h"
#include "air/x64_layout.h"

typedef struct {
  AirAllocation a;
  X64Layout layout;
  AirOffsets off;
  X64Stream code;
} Compiled;

static void compiled_release(Compiled *c) {
  free(c->a.last); free(c->a.reg); free(c->a.spill);
  free(c->a.var_reg); free(c->a.var_slot);
  free(c->layout.arg_is_reg); free(c->layout.arg_loc);
  free(c->off.value); free(c->off.end); free(c->off.block);
  free(c->off.blob_refs); free(c->off.laddr_refs);
  free(c->code.bytes);
  *c = (Compiled){0};
}

static void compile(AirFunction *f, uint8_t opt_flags, Compiled *out) {
  f->x64_opt_flags = opt_flags;
  assert(air_valid(f));
  assert(air_optimize(f, &out->a));
  assert(air_valid(f));
  assert(x64_allocate(f, &out->a, &out->layout));
  assert(x64_generate(f, &out->a, &out->layout, &out->off, &out->code));
}

/* One address constant defined before a call and loaded after it. */
static void spill_slot_and_size(void) {
  AirValue v[] = {
    {.op=AIR_DATA_ADDR, .type=AIR_U64, .aux=0},       /* 0: crosses the call */
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},             /* 1: call target */
    {.op=AIR_CALL, .type=AIR_I64, .a=1, .aux=0},      /* 2 */
    {.op=AIR_LOAD, .type=AIR_I64, .a=0, .aux=8},      /* 3: use after the call */
  };
  AirBlock b[] = {{.start=0, .end=4, .exit=AIR_RET, .result=3}};
  uint8_t abi[] = {0};
  AirCall calls[] = {{.nargs=0}};
  AirFunction f = {
    .v=v, .nv=4, .block=b, .nb=1, .argc=1, .param_f64=abi,
    .calls=calls, .ncalls=1,
  };
  Compiled plain = {0}, remat = {0};
  compile(&f, 0, &plain);
  assert(plain.a.reg[0] < 0 && plain.a.spill[0] >= 0);
  unsigned plain_slots = plain.a.slots, plain_len = plain.code.len;

  f.x64_opt_flags = 0; /* air_optimize rewrites the IR; reset before reuse */
  /* Rebuild the input: the first run consumed liveness and folded markers. */
  AirValue v2[] = {
    {.op=AIR_DATA_ADDR, .type=AIR_U64, .aux=0},
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},
    {.op=AIR_CALL, .type=AIR_I64, .a=1, .aux=0},
    {.op=AIR_LOAD, .type=AIR_I64, .a=0, .aux=8},
  };
  AirBlock b2[] = {{.start=0, .end=4, .exit=AIR_RET, .result=3}};
  AirFunction f2 = {
    .v=v2, .nv=4, .block=b2, .nb=1, .argc=1, .param_f64=abi,
    .calls=calls, .ncalls=1,
  };
  compile(&f2, AIR_X64_OPT_REMAT, &remat);
  assert(remat.a.spill[0] == X64_REMAT && remat.a.reg[0] < 0);
  assert(remat.a.slots < plain_slots);
  assert(remat.code.len < plain_len);
  assert(remat.layout.remat_values == 1);
  compiled_release(&plain);
  compiled_release(&remat);
}

#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>

static unsigned callback_count;
static uint64_t count_callback(void) { callback_count++; return 0; }

/* Block address crosses a call, then becomes the computed-goto target. */
static void execute_differential(void) {
  uint64_t results[2] = {0, 0};
  unsigned slots[2] = {0, 0};
  unsigned sizes[2] = {0, 0};
  for (unsigned mode = 0; mode < 2; mode++) {
    /* Keep the computed jump: a SELECT of two labels is not an AIR_LADDR,
     * so the direct-edge canonicalizer leaves it opaque while both label
     * constants stay live across the call. */
    AirValue v[] = {
      {.op=AIR_LADDR, .type=AIR_U64, .aux=2},          /* 0: crosses the call */
      {.op=AIR_LADDR, .type=AIR_U64, .aux=2},          /* 1: crosses the call */
      {.op=AIR_ARG, .type=AIR_I64, .imm=0},            /* 2: callback/cond */
      {.op=AIR_CALL, .type=AIR_I64, .a=2, .aux=0},     /* 3 */
      {.op=AIR_IMM, .type=AIR_I64, .imm=7},            /* 4 */
      {.op=AIR_IMM, .type=AIR_I64, .imm=42},           /* 5 */
      {.op=AIR_SELECT, .type=AIR_U64, .a=2, .b=0, .c=1}, /* 6 */
      {.op=AIR_IMM, .type=AIR_I64, .imm=7},            /* 7 */
      {.op=AIR_IMM, .type=AIR_I64, .imm=42},           /* 8 */
    };
    AirBlock b[] = {
      {.start=0, .end=7, .exit=AIR_JMPI, .result=6},
      {.start=7, .end=8, .exit=AIR_RET, .result=7},
      {.start=8, .end=9, .exit=AIR_RET, .result=8},
    };
    uint8_t abi[] = {0};
    AirCall calls[] = {{.nargs=0}};
    AirFunction f = {
      .v=v, .nv=9, .block=b, .nb=3, .argc=1, .param_f64=abi,
      .calls=calls, .ncalls=1,
      .x64_opt_flags = mode ? AIR_X64_OPT_REMAT : 0,
    };
    Compiled c = {0};
    compile(&f, f.x64_opt_flags, &c);
    assert((c.a.spill[0] == X64_REMAT) == (mode != 0));
    slots[mode] = c.a.slots;
    sizes[mode] = c.code.len;

    void *page = mmap(NULL, c.code.len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    assert(page != MAP_FAILED);
    memcpy(page, c.code.bytes, c.code.len);
    assert(!mprotect(page, c.code.len, PROT_READ|PROT_EXEC));
    uint64_t (*fn)(uint64_t (*)(void)) = page;
    callback_count = 0;
    results[mode] = fn(count_callback);
    assert(callback_count == 1);
    assert(!munmap(page, c.code.len));
    compiled_release(&c);
  }
  assert(results[0] == 42 && results[1] == 42);
  assert(slots[1] < slots[0]);
  assert(sizes[1] < sizes[0]);
}
#endif

/* No candidate: the opt-in flag must not change a single byte. */
static void default_path_identical(void) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},
    {.op=AIR_IMM, .type=AIR_I64, .imm=5},
    {.op=AIR_ADD, .type=AIR_I64, .a=0, .b=1},
  };
  AirBlock b[] = {{.start=0, .end=3, .exit=AIR_RET, .result=2}};
  uint8_t abi[] = {0};
  AirFunction f = {.v=v, .nv=3, .block=b, .nb=1, .argc=1, .param_f64=abi};
  Compiled plain = {0}, remat = {0};
  compile(&f, 0, &plain);
  AirValue v2[] = {
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},
    {.op=AIR_IMM, .type=AIR_I64, .imm=5},
    {.op=AIR_ADD, .type=AIR_I64, .a=0, .b=1},
  };
  AirBlock b2[] = {{.start=0, .end=3, .exit=AIR_RET, .result=2}};
  AirFunction f2 = {.v=v2, .nv=3, .block=b2, .nb=1, .argc=1, .param_f64=abi};
  compile(&f2, AIR_X64_OPT_REMAT, &remat);
  assert(remat.layout.remat_values == 0);
  assert(plain.code.len == remat.code.len);
  assert(!memcmp(plain.code.bytes, remat.code.bytes, plain.code.len));
  compiled_release(&plain);
  compiled_release(&remat);
}

int main(void) {
  spill_slot_and_size();
  default_path_identical();
#if defined(__linux__) && defined(__x86_64__)
  execute_differential();
#endif
  puts("air_remat: ok");
  return 0;
}
