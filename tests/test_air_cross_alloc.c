#undef NDEBUG
#define _GNU_SOURCE
#include "air/air.h"
#include "air/tier.h"
#include "air/block_cross_ssa.h"
#include "air/x64_layout.h"
#include <assert.h>
#include <sys/mman.h>

#include "air/x64_cross_alloc.h"

#define V(OP, A, B, I)                                                                             \
  (AirValue) { .op = AIR_##OP, .type = AIR_U64, .a = A, .b = B, .imm = I }

static void check_code(AirFunction *f, AirCrossLower *l) {
  AirAllocation a = {0};
  AirOffsets off = {0};
  X64Layout layout = {0};
  X64Stream code = {0};
  assert(air_reserve_values(f, &a));
  for (unsigned b = 0; b < f->nb; b++)
    air_liveness_block(f, &a, f->block + b);
  assert(x64_allocate_mode(f, &a, &layout, NULL, 0, l->regs, l->nlocations));
  assert(!a.var_slots && x64_verify_allocation(f, &a, &layout));
  assert(x64_generate_mode(f, &a, &layout, &off, &code, 0));
  void *page = mmap(NULL, code.len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  memcpy(page, code.bytes, code.len);
  assert(!mprotect(page, code.len, PROT_READ | PROT_EXEC));
  uint64_t (*fn)(uint64_t) = page;
  for (unsigned i = 0; i < 128; i++)
    assert(fn(i) == (i % 2 ? 73 : 31));
  assert(!munmap(page, code.len));
  free(code.bytes);
  free(layout.arg_is_reg);
  free(layout.arg_loc);
  free(off.value);
  free(off.end);
  free(off.block);
  free(off.blob_refs);
  free(off.laddr_refs);
  free(a.var_reg);
  free(a.var_slot);
  free(a.reg);
  free(a.spill);
  free(a.last);
  air_allocation_segments_dispose(&a);
}

static void loop(void) {
  /* Duplicate switch edges enter the same header. The backedge swaps
   * two simultaneous phi inputs, which must not overwrite one another. */
  AirValue v[] = {V(ARG, 0, 0, 0),  V(VSET, 0, 0, 0), V(IMM, 0, 0, 31),  V(VSET, 2, 0, 1),
                  V(IMM, 0, 0, 73), V(VSET, 4, 0, 2), V(VGET, 0, 0, 0),  V(VGET, 0, 0, 1),
                  V(VGET, 0, 0, 1), V(VGET, 0, 0, 2), V(VSET, 9, 0, 1),  V(VSET, 8, 0, 2),
                  V(VGET, 0, 0, 0), V(IMM, 0, 0, 1),  V(SUB, 12, 13, 0), V(VSET, 14, 0, 0)};
  AirBlock b[] = {{.end = 6, .exit = AIR_SWITCH, .result = 0},
                  {.start = 6, .end = 7, .exit = AIR_JNZ, .result = 6, .target = 3},
                  {.start = 7, .end = 8, .exit = AIR_RET, .result = 7},
                  {.start = 8, .end = 16, .exit = AIR_JMP, .target = 1}};
  AirSwitch sw = {0, 2, 1};
  AirSwitchCase cases[] = {{.key = 1, .block = 1}, {.key = 2, .block = 1}};
  AirVar slots[] = {{AIR_U64, 4}, {AIR_U64, 4}, {AIR_U64, 3}};
  AirFunction f = {.block = b,
                   .nb = 4,
                   .v = v,
                   .nv = 16,
                   .vars = slots,
                   .nvars = 3,
                   .argc = 1,
                   .param_f64 = (uint8_t[]){0},
                   .switches = &sw,
                   .nswitches = 1,
                   .switch_cases = cases,
                   .nswitch_cases = 2,
                   .is_aot = 1};
  AirCrossSource source[] = {
      {1, 42, AIR_U64, 1, 64, 1}, {2, 43, AIR_U64, 1, 64, 1}, {3, 44, AIR_U64, 1, 64, 1}};
  for (unsigned i = 0; i < 2; i++) {
    AirCrossRequest r = {.source = source, .count = 3};
    AirCross x = {0};
    AirCrossLower l = {0};
    assert(air_cross_build(&x, &f, &r) && r.phis == 3 && r.inputs == 12);

    assert(x64_cross_plan(&x, &l) && air_cross_lower(&x, &l));
    assert(r.splits == 3 && l.nlocations == 3);
    if (i == 1)
      l.out.x64_opt_flags |= AIR_X64_OPT_GRAPH_REGALLOC;
    check_code(&l.out, &l);
    air_cross_dispose(&l);
    air_cross_free(&x);
  }
}

static void boundary(void) {
  unsigned n = 65536;
  AirValue *v = calloc(n + 5, sizeof *v);
  assert(v);
  for (unsigned i = 0; i < n; i++)
    v[i] = V(IMM, 0, 0, i);
  v[n] = V(ARG, 0, 0, 0);
  v[n + 1] = V(VSET, n, 0, 0);
  v[n + 2] = V(VGET, 0, 0, 0);
  v[n + 3] = V(VSET, n + 2, 0, 0);
  v[n + 4] = V(VGET, 0, 0, 0);
  AirBlock b[] = {{.end = n + 2, .exit = AIR_JNZ, .result = n, .target = 2},
                  {.start = n + 2, .end = n + 4, .exit = AIR_NEXT},
                  {.start = n + 4, .end = n + 5, .exit = AIR_RET, .result = n + 4}};
  AirVar slot = {AIR_U64, 4};
  AirFunction f = {.block = b, .nb = 3, .v = v, .nv = n + 5, .vars = &slot, .nvars = 1, .argc = 1};
  AirCrossSource source = {n + 1, n + 2, AIR_U64, 1, 64, 1};
  AirCrossRequest r = {.source = &source, .count = 1};
  AirCross x = {0};
  AirCrossLower l = {0};
  assert(air_cross_build(&x, &f, &r) && r.phis == 1 && x.phi[1].id > n);
  assert(x64_cross_plan(&x, &l) && air_cross_lower(&x, &l));
  assert(r.trivial == 1 && !r.splits && l.nlocations == 1 && l.regs[0] >= 0);
  assert(x.value[n + 5].root == n + 1);
  air_cross_dispose(&l);
  air_cross_free(&x);
  free(v);
}

/* Exercise the public compilation entry point. Capture the number of
 * words needed by the planner on the scheduled function and fail only
 * that calloc in a fresh compilation. The original adapter must then
 * produce the same bytes as if it had been explicitly requested. */
static size_t fail_words;
void *__real_calloc(size_t count, size_t size);
void *__wrap_calloc(size_t count, size_t size) {
  if (fail_words && count == fail_words && size == sizeof(unsigned)) {
    fail_words = 0;
    return NULL;
  }
  return __real_calloc(count, size);
}

static void fallback(void) {
  enum { N = 82 };
  AirBlock blocks[N];
  AirValue values[5 * N];
  AirVar slot = {AIR_U64, 2 * N};
  AirCrossSource source = {1, 123, AIR_U64, 1, 64, 1};
  unsigned m = 0;
  values[m++] = V(ARG, 0, 0, 0);
  values[m++] = V(VSET, 0, 0, 0);
  blocks[0] = (AirBlock){.end = m, .exit = AIR_NEXT};
  for (unsigned i = 1; i < N - 1; i++) {
    unsigned start = m;
    values[m++] = V(VGET, 0, 0, 0);
    values[m++] = V(IMM, 0, 0, 17 + i);
    values[m++] = V(ADD, start, start + 1, 0);
    values[m++] = V(VSET, start + 2, 0, 0);
    values[m++] = V(AND, start, start + 1, 0);
    blocks[i] = (AirBlock){.start = start,
                           .end = m,
                           .exit = i == N - 2 ? AIR_NEXT : AIR_JNZ,
                           .result = start + 4,
                           .target = i == N - 2 ? 0 : i + 2};
  }
  values[m++] = V(VGET, 0, 0, 0);
  blocks[N - 1] = (AirBlock){.start = m - 1, .end = m, .exit = AIR_RET, .result = m - 1};
  AirFunction input = {.is_aot = 1,
                       .block = blocks,
                       .nb = N,
                       .v = values,
                       .nv = m,
                       .vars = &slot,
                       .nvars = 1,
                       .argc = 1,
                       .param_f64 = (uint8_t[]){0}};
  AirMachineCode mc[3] = {0};
  size_t words = 0;
  for (unsigned i = 0; i < 3; i++) {
    AirFunction f = {0};
    AirCrossRequest r = {.source = &source, .count = 1, .allocate = i != 0};
    assert(air_function_clone(&input, &f));
    if (i == 2)
      fail_words = words;
    assert(air_compile_cross(&f, &mc[i], NULL, NULL, &r));
    assert(!fail_words && r.applied && r.allocated == (i == 1));
    if (i == 1) {
      AirCross x = {0};
      assert(air_cross_build(&x, &f, &r));
      words = x.max_id + 1 + 2 * f.nb;
      air_cross_free(&x);
    }
    air_function_free(&f);
  }
  assert(mc[0].size == mc[2].size && !memcmp(mc[0].bytes, mc[2].bytes, mc[0].size));
  for (unsigned i = 0; i < 3; i++)
    air_machine_code_dispose(&mc[i]);
}

int main(void) {
  fallback();
  loop();
  boundary();
  return 0;
}
