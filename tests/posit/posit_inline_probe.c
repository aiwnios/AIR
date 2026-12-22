/* Bit-exactness probe for the fully inlined AIR Posit recipe.
 *
 * This recipe is deliberately not wired into codegen: on the reference
 * x86-64 host it measured 2-5x slower than the optimized kernel call for
 * every add/sub/mul width, so the caller keeps the helper. The probe keeps
 * the lowering honest if it is ever reconsidered: it JITs the recipe and
 * compares every result with the reference kernel over boundary encodings
 * and random full-range words. Division has no AIR 128/64 opcode and is
 * not part of the recipe. */
#undef NDEBUG
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "air/air.h"
#include "air/x64_layout.h"
#include "air/posit.h"
#include "posit_inline.h"

typedef struct { AirValue *v; unsigned nv, cap; } Values;
static unsigned emit_value(void *ctx, AirValue value) {
  Values *g = ctx;
  assert(g->nv < g->cap);
  g->v[g->nv] = value;
  return g->nv++;
}

typedef uint64_t (*PositFn)(uint64_t, uint64_t);

static PositFn build(unsigned width, AirPositInlineOp op) {
  static AirValue v[8192];
  static AirBlock blk[1];
  static AirVar vars[2];
  Values g = {v, 0, 8192};
  AirPositInlineBuilder b = {&g, emit_value};
  unsigned a = emit_value(&g, (AirValue){.op=AIR_ARG, .type=AIR_U64, .imm=0});
  unsigned c = emit_value(&g, (AirValue){.op=AIR_ARG, .type=AIR_U64, .imm=1});
  unsigned r = air_posit_inline_op(&b, width, op, a, c);
  blk[0] = (AirBlock){.start=0, .end=g.nv, .exit=AIR_RET, .result=r, .target=0};
  vars[0] = (AirVar){.type=AIR_U64};
  vars[1] = (AirVar){.type=AIR_U64};
  uint8_t abi[2] = {0,0};
  AirFunction f = {.v=v, .nv=g.nv, .block=blk, .nb=1, .vars=vars, .nvars=2,
                   .argc=2, .param_f64=abi};
  AirAllocation alloc = {0};
  X64Layout layout = {0};
  X64Stream code = {0};
  AirOffsets off = {0};
  assert(air_valid(&f) && air_optimize(&f, &alloc) && air_valid(&f));
  assert(x64_allocate(&f, &alloc, &layout));
  assert(x64_generate(&f, &alloc, &layout, &off, &code));
  void *buf = mmap(NULL, code.len, PROT_READ|PROT_WRITE,
                   MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  assert(buf != MAP_FAILED);
  memcpy(buf, code.bytes, code.len);
  assert(!mprotect(buf, code.len, PROT_READ|PROT_EXEC));
  fprintf(stderr, "width=%u op=%d air_values=%u code_bytes=%u\n",
          width, (int)op, g.nv, code.len);
  free(alloc.last); free(alloc.reg); free(alloc.spill);
  free(alloc.var_reg); free(alloc.var_slot);
  free(layout.arg_is_reg); free(layout.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
  return (PositFn)buf;
}

static uint32_t seed = 0x1234567u;
static uint32_t next(void) {
  seed ^= seed << 13;
  seed ^= seed >> 17;
  seed ^= seed << 5;
  return seed;
}

static uint64_t reference(unsigned width, AirPositInlineOp op, uint64_t x, uint64_t y) {
  if (width == 32)
    return op == AIR_POSIT_INLINE_ADD ? air_posit32_add((uint32_t)x, (uint32_t)y)
         : op == AIR_POSIT_INLINE_SUB ? air_posit32_sub((uint32_t)x, (uint32_t)y)
         : air_posit32_mul((uint32_t)x, (uint32_t)y);
  return op == AIR_POSIT_INLINE_ADD ? air_posit64_add(x, y)
       : op == AIR_POSIT_INLINE_SUB ? air_posit64_sub(x, y)
       : air_posit64_mul(x, y);
}

static int check(PositFn fn, unsigned width, AirPositInlineOp op,
                 uint64_t x, uint64_t y) {
  uint64_t got = fn(x, y), want = reference(width, op, x, y);
  if (got != want) {
    printf("FAIL width=%u op=%d %016llx,%016llx got=%016llx want=%016llx\n",
           width, (int)op, (unsigned long long)x, (unsigned long long)y,
           (unsigned long long)got, (unsigned long long)want);
    return 0;
  }
  return 1;
}

int main(void) {
  for (unsigned width = 32; width <= 64; width += 32) {
    uint64_t sign = UINT64_C(1) << (width - 1);
    uint64_t mask = (sign << 1) - 1;
    uint64_t edge[] = {0, 1, 2, sign - 2, sign - 1, sign, sign + 1, sign + 2,
                       2 * sign - 2, 2 * sign - 1, sign / 2, sign / 2 + 1,
                       sign / 2 - 2};
    unsigned nedges = sizeof edge / sizeof edge[0];
    for (int op = 0; op < 3; ++op) {
      PositFn fn = build(width, (AirPositInlineOp)op);
      for (unsigned i = 0; i < nedges; ++i)
        for (unsigned j = 0; j < nedges; ++j)
          if (!check(fn, width, (AirPositInlineOp)op,
                     edge[i] & mask, edge[j] & mask)) return 1;
      for (unsigned i = 0; i < 200000; ++i) {
        uint64_t x = ((uint64_t)next() << 32 | next()) & mask;
        uint64_t y = ((uint64_t)next() << 32 | next()) & mask;
        if (!check(fn, width, (AirPositInlineOp)op, x, y)) return 1;
      }
      printf("PASS width=%u op=%d\n", width, op);
    }
  }
  puts("POSIT_INLINE_RECIPE_PASS");
  return 0;
}
