#undef NDEBUG
#define _GNU_SOURCE
#include "air/air.h"
#include "air/block_cross_ssa.h"
#include "air/tier.h"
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
  X64Holes holes = {.out = l->live_out};
  assert(x64_allocate_mode(f, &a, &layout, NULL, 0, l->regs, l->nlocations, &holes));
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
  free(holes.tree);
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
  for (unsigned i = 0; i < 3; i++) {
    AirCrossRequest r = {.source = source, .count = 3};
    AirCross x = {0};
    AirCrossLower l = {0};
    assert(air_cross_build(&x, &f, &r) && r.phis == 3 && r.inputs == 12);

    assert(x64_cross_plan(&x, &l) && air_cross_lower(&x, &l));
    assert(r.splits == 3 && l.nlocations == 3);
    if (i == 1)
      l.out.x64_opt_flags |= AIR_X64_OPT_GRAPH_REGALLOC;
    if (i == 2)
      l.out.x64_opt_flags |= AIR_X64_OPT_GLOBAL_REGALLOC;
    for (unsigned b = 4; b < l.out.nb; ++b)
      assert(l.live_out[b] == l.borders[1]);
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
  AirMachineCode mc[4] = {0};
  size_t words[2] = {0};
  for (unsigned i = 0; i < 4; i++) {
    AirFunction f = {0};
    AirCrossRequest r = {.source = &source, .count = 1, .allocate = i != 0};
    assert(air_function_clone(&input, &f));
    if (i >= 2)
      fail_words = words[i - 2];
    assert(air_compile_cross(&f, &mc[i], NULL, NULL, &r));
    assert(!fail_words && r.applied && r.allocated == (i == 1));
    if (i == 1) {
      AirCross x = {0};
      assert(air_cross_build(&x, &f, &r));
      words[0] = x.max_id + 1 + 2 * f.nb;
      AirCrossLower l = {0};
      assert(x64_cross_plan(&x, &l) && air_cross_lower(&x, &l));
      words[1] = 2 * l.out.nv; /* failure after the full SSA lowering */
      air_cross_dispose(&l);
      air_cross_free(&x);
    }
    air_function_free(&f);
  }
  for (unsigned i = 2; i < 4; i++)
    assert(mc[0].size == mc[i].size && !memcmp(mc[0].bytes, mc[i].bytes, mc[0].size));
  for (unsigned i = 0; i < 4; i++)
    air_machine_code_dispose(&mc[i]);
}

/* Same physical number in two classes. The longer first snapshot must
 * survive the shorter second one. A through block has no VGET at all. */
static void intervals(void) {
  enum { G = 1u << 12, X = 1u << 28 };
  AirValue v[15] = {V(VGET, 0, 0, 0), V(VGET, 0, 0, 0)};
  v[7] = V(ADD, 0, 1, 0);
  v[8] = V(VSET, 7, 0, 0);
  v[10] = V(VGET, 0, 0, 1);
  v[10].type = AIR_F64;
  AirBlock b[] = {{.end = 9}, {.start = 9, .end = 10}, {.start = 10, .end = 15}};
  AirVar slots[] = {{AIR_U64, 3}, {AIR_F64, 1}};
  AirFunction f = {.block = b, .nb = 3, .v = v, .nv = 15, .vars = slots, .nvars = 2};
  AirAllocation a = {.last = (unsigned[15]){5, 3, [10] = 13}, .var_reg = (int[]){12, 12}};
  X64Holes h = {.out = (unsigned[]){G | X, G | X, G}, .palette = {G, G}};
  assert(x64_holes_build(&f, &a, &h, 2));
  for (unsigned i = 0; i < 15; i++)
    for (unsigned end = i + 1; end <= 16; end++) {
      assert(x64_hole_free(&h, 0, i, end) == (i >= 5 && end <= 7 ? G : 0));
      assert(x64_hole_free(&h, 1, i, end) == (i >= 13 ? G : 0));
    }
  free(h.tree);
}

/* Exhaust both ordinary pools with independent expressions and check
 * that both allocators actually use the hole, then deny that same hole
 * by making the color live through the block. */
static void pressure(void) {
  enum { N = 20, R = 12 };
  for (unsigned fp = 0; fp < 2; fp++) {
    AirType type = fp ? AIR_F64 : AIR_U64;
    AirVar slot = {type, 1};
    AirValue v[3 * N];
    v[0] = (AirValue){.op = AIR_ARG, .type = type};
    unsigned n = 1;
    AirOp op = fp ? AIR_FADD : AIR_ADD;
    for (unsigned i = 0; i < N; i++) {
      v[n] = (AirValue){.op = AIR_IMM, .imm = i + 1, .type = type};
      n++;
      v[n] = (AirValue){.op = op, .a = 0, .b = n - 1, .type = type};
      n++;
    }
    unsigned prev = 2;
    for (unsigned i = 1; i < N; i++) {
      v[n] = (AirValue){.op = op, .a = prev, .b = 2 * i + 2, .type = type};
      prev = n++;
    }
    AirBlock b = {.end = n, .result = prev, .exit = AIR_RET};
    AirFunction f = {.block = &b,
                     .nb = 1,
                     .v = v,
                     .nv = n,
                     .vars = &slot,
                     .nvars = 1,
                     .argc = 1,
                     .param_f64 = (uint8_t[]){fp},
                     .ret_f64 = fp,
                     .is_aot = 1};
    for (unsigned seg = 0; seg < 2; seg++)
      for (unsigned busy = 0; busy < 2; busy++) {
        f.x64_opt_flags = seg ? AIR_X64_OPT_GLOBAL_REGALLOC : 0;
        X64Layout l = {0};
        AirAllocation a = {0};
        unsigned out = busy << (R + 16 * fp);
        X64Holes h = {.out = &out};
        assert(air_reserve_values(&f, &a));
        air_liveness_block(&f, &a, &b);
        assert(x64_allocate_mode(&f, &a, &l, NULL, 0, (int[]){R}, 1, &h));
        assert(!!(seg ? h.segmented : h.local) == !busy);
        assert(fp || (a.saved_gprs & (1u << R)));
        assert(x64_verify_allocation(&f, &a, &l));
        free(h.tree);
        free(l.arg_is_reg);
        free(l.arg_loc);
        free(a.var_reg);
        free(a.var_slot);
        free(a.reg);
        free(a.spill);
        free(a.last);
        air_allocation_segments_dispose(&a);
      }
  }
}

/* A private full-width frame word competes with an SSA home. In the
 * busy case only the live-through mask can prevent the wrong promotion. */
static void frame_hole(void) {
  AirValue v[] = {V(FRAME_ADDR, 0, 0, -8), V(ARG, 0, 0, 0),  V(STORE, 0, 1, 0),
                  V(LOAD, 0, 0, 0),        V(LOAD, 0, 0, 0), V(ADD, 3, 4, 0)};
  v[2].aux = v[3].aux = v[4].aux = 8;
  AirBlock b = {.end = 6, .result = 5, .exit = AIR_RET};
  int assigned[] = {3, 12, 13, 14, 15};
  AirVar vars[5];
  for (unsigned i = 0; i < 5; i++)
    vars[i] = (AirVar){AIR_U64, 1};
  AirFunction f = {.block = &b,
                   .nb = 1,
                   .v = v,
                   .nv = 6,
                   .vars = vars,
                   .nvars = 5,
                   .frame_size = 8,
                   .argc = 1,
                   .param_f64 = (uint8_t[]){0},
                   .is_aot = 1};
  for (unsigned busy = 0; busy < 2; busy++) {
    X64Layout l = {0};
    AirAllocation a = {0};
    unsigned out = ~0u ^ ((1u - busy) << 12);
    X64Holes h = {.out = &out};
    assert(air_reserve_values(&f, &a));
    air_liveness_block(&f, &a, &b);
    assert(x64_allocate_mode(&f, &a, &l, NULL, 0, assigned, 5, &h));
    assert(h.frames == !busy && l.registered_frame_slots == !busy);
    assert(busy || l.frame_regs[0] == 12);
    assert(!x64_hole_free(&h, 0, 0, 1));
    assert(x64_verify_allocation(&f, &a, &l));
    free(h.tree);
    free(l.arg_is_reg);
    free(l.arg_loc);
    free(a.var_reg);
    free(a.var_slot);
    free(a.reg);
    free(a.spill);
    free(a.last);
    air_allocation_segments_dispose(&a);
  }
}

/* A caller's register return home is an implicit frame write, even if
 * the callee is described as read-only. Check both the 16-byte and
 * 32-byte padded homes, preserving provably disjoint frame promotion. */
static void frame_result_footprints(void) {
  unsigned abis[] = {AIR_ABI_INTEGER | (AIR_ABI_SSE << 2), AIR_ABI_SSE128,
                      AIR_ABI_X87, AIR_ABI_COMPLEX_X87};
  for (unsigned j = 0; j < sizeof abis / sizeof *abis; j++) {
    unsigned words = abis[j] == AIR_ABI_COMPLEX_X87 ? 4 : 2;
    for (unsigned lane = 0; lane < 6; lane++) {
      int offset = -48 + 8 * (int)lane;
      AirValue v[] = {V(FRAME_ADDR, 0, 0, offset), V(IMM, 0, 0, 123),
                      V(STORE, 0, 1, 0), V(IMM, 0, 0, 1), V(CALL, 3, 0, 0),
                      V(LOAD, 0, 0, 0), V(LOAD, 0, 0, 0), V(ADD, 5, 6, 0)};
      v[2].aux = v[5].aux = v[6].aux = 8;
      AirCall call = {.sysv_ret_abi = abis[j], .sysv_ret_offset = -48,
                      .frame_read_only = 1, .mem_read_only = 1};
      AirBlock block = {.end = 8, .exit = AIR_RET, .result = 7};
      AirFunction f = {.v = v, .nv = 8, .block = &block, .nb = 1,
                       .calls = &call, .ncalls = 1, .frame_size = 48, .is_aot = 1};
      AirAllocation a = {0};
      unsigned weights[X64_FRAME_WORDS] = {0};
      assert(air_reserve_values(&f, &a));
      air_liveness_block(&f, &a, &block);
      air_plan_native_operands(&f, &a, 1);
      uint64_t expected = lane < words ? 0 : UINT64_C(1) << (5 - lane);
      assert(x64_frame_weights(&f, &a, weights) == expected);
      free(a.reg); free(a.spill); free(a.last);
      free(a.var_reg); free(a.var_slot); air_allocation_segments_dispose(&a);
    }
  }
}

typedef struct { uint64_t i; double d; } FrameResultPair;
static FrameResultPair frame_result_pair(void) { return (FrameResultPair){456, 3.25}; }

/* The hot path naturally colors all five saved GPRs. The cold path
 * can borrow one color, but not for a word overwritten by this call. */
static void frame_result_hole(void) {
  for (unsigned lane = 0; lane < 3; lane++) {
    int offset = -32 + 8 * (int)lane;
    AirValue v[64] = {0};
    AirVar vars[5];
    AirBlock blocks[65] = {0};
    AirCrossSource source[5] = {0};
    unsigned m = 0;
    for (unsigned j = 0; j < 5; j++) {
      vars[j] = (AirVar){AIR_U64, 2};
      source[j] = (AirCrossSource){j + 1, j + 1, AIR_U64, 1, 64, 1};
      v[m++] = V(ARG, 0, 0, j);
      v[m] = V(VSET, m - 1, 0, j); m++;
    }
    v[m++] = V(ARG, 0, 0, 5);
    blocks[0] = (AirBlock){.end = m, .exit = AIR_JNZ, .result = m - 1, .target = 2};
    unsigned start = m;
    for (unsigned j = 0; j < 5; j++) v[m++] = V(VGET, 0, 0, j);
    v[m++] = V(ADD, start, start + 1, 0);
    for (unsigned j = 2; j < 5; j++) { v[m] = V(ADD, m - 1, start + j, 0); m++; }
    blocks[1] = (AirBlock){.start = start, .end = m, .exit = AIR_RET, .result = m - 1};
    for (unsigned j = 2; j < 64; j++)
      blocks[j] = (AirBlock){.start = m, .end = m, .exit = AIR_NEXT};
    start = m;
    v[m++] = V(FRAME_ADDR, 0, 0, offset);
    v[m++] = V(IMM, 0, 0, 123);
    v[m] = V(STORE, start, start + 1, 0); v[m++].aux = 8;
    v[m++] = V(IMM, 0, 0, (uintptr_t)frame_result_pair);
    v[m++] = V(CALL, start + 3, 0, 0);
    v[m++] = V(FRAME_ADDR, 0, 0, offset);
    v[m] = V(LOAD, m - 1, 0, 0); v[m++].aux = 8;
    v[m++] = V(FRAME_ADDR, 0, 0, offset);
    v[m] = V(LOAD, m - 1, 0, 0); v[m++].aux = 8;
    v[m++] = V(ADD, start + 6, start + 8, 0);
    blocks[64] = (AirBlock){.start = start, .end = m, .exit = AIR_RET, .result = m - 1};
    AirCall call = {.sysv_ret_abi = AIR_ABI_INTEGER | (AIR_ABI_SSE << 2),
                    .sysv_ret_offset = -32, .frame_read_only = 1, .mem_read_only = 1};
    AirFunction f = {.block = blocks, .nb = 65, .v = v, .nv = m, .frame_size = 32,
                     .calls = &call, .ncalls = 1, .vars = vars, .nvars = 5, .is_aot = 1,
                     .argc = 6, .param_f64 = (uint8_t[6]){0}};
    assert(air_valid(&f));
    for (unsigned enabled = 0; enabled < 2; enabled++) {
      AirCrossRequest request = {.source = source, .count = 5, .allocate = 1};
      AirCross x = {0}; AirCrossLower lower = {0};
      assert(air_cross_build(&x, &f, &request) && x64_cross_plan(&x, &lower) &&
             air_cross_lower(&x, &lower) && lower.nlocations == 5);
      AirFunction *g = &lower.out;
      AirAllocation a = {0}; X64Layout layout = {0}; X64Holes holes = {.out = lower.live_out};
      assert(air_reserve_values(g, &a));
      for (unsigned j = 0; j < g->nb; j++) air_liveness_block(g, &a, &g->block[j]);
      assert(x64_allocate_mode(g, &a, &layout, NULL, 0, lower.regs, lower.nlocations,
                               enabled ? &holes : NULL));
      assert(x64_verify_allocation(g, &a, &layout));
      assert(holes.frames == (enabled && lane == 2));
      X64Stream code = {0}; AirOffsets off = {0};
      assert(x64_generate_mode(g, &a, &layout, &off, &code, 0));
      void *page = mmap(NULL, code.len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      assert(page != MAP_FAILED); memcpy(page, code.bytes, code.len);
      assert(!mprotect(page, code.len, PROT_READ | PROT_EXEC));
      uint64_t (*fn)(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t) = page;
      assert(fn(1,2,3,4,5,0) == 15);
      assert(fn(1,2,3,4,5,1) == (lane == 0 ? 912 : lane == 1 ? UINT64_C(0x8014000000000000) : 246));
      assert(!munmap(page, code.len));
      free(code.bytes); free(holes.tree); free(layout.arg_is_reg); free(layout.arg_loc);
      free(off.value); free(off.end); free(off.block); free(off.blob_refs); free(off.laddr_refs);
      free(a.var_reg); free(a.var_slot); free(a.reg); free(a.spill); free(a.last);
      air_allocation_segments_dispose(&a); air_cross_dispose(&lower); air_cross_free(&x);
    }
  }
}

/* Unified vector widths are outside scalar SSA allocation. The sidecar
 * must decline before reconstructing opaque or transported vector homes. */
static void reject_vector_homes(void) {
  for (unsigned width = 16; width <= 64; width *= 2) {
    AirValue values[] = {V(FRAME_ADDR, 0, 0, -128),
                         {.op = AIR_V128_LOAD, .a = 0, .type = AIR_SVEC, .vec_bytes = width},
                         V(FRAME_ADDR, 0, 0, -64), V(V128_STORE, 2, 1, 0), V(IMM, 0, 0, 0)};
    AirBlock block = {.end = 5, .exit = AIR_RET, .result = 4};
    AirVar var = {.type = AIR_SVEC, .vec_bytes = width};
    AirCrossRequest r = {0};
    AirCross x = {0};
    AirFunction f = {.v = values, .nv = 5, .block = &block, .nb = 1, .frame_size = 128};
    assert(air_valid(&f) && !air_cross_build(&x, &f, &r));
    /* The separate vector-home guard must also reject an unused home. */
    f.v = values + 4; f.nv = 1; block.end = 1; block.result = 0;
    f.vars = &var; f.nvars = 1;
    assert(air_valid(&f) && !air_cross_build(&x, &f, &r));
    air_cross_free(&x);
  }
}

int main(void) {
  reject_vector_homes();
  frame_result_footprints();
  frame_result_hole();
  frame_hole();
  intervals();
  pressure();
  fallback();
  loop();
  boundary();
  return 0;
}
