#undef NDEBUG
#define _GNU_SOURCE
#include "air/air.h"
#include "air/block_cross_ssa.h"
#include "air/block_svec.h"
#include "air/tier.h"
#include "air/x64_layout.h"
#include <assert.h>
#include <sys/mman.h>

#include "air/block_sched.h"
#include "air/x64_ra_ssa.h"

#define V(OP, A, B, I)                                                                             \
  (AirValue) { .op = AIR_##OP, .type = AIR_U64, .a = A, .b = B, .imm = I }

static size_t fail_words, fail_bytes;
/* The inline allocator calls ordinary malloc/realloc in this TU. The
 * linker redirects those calls to the test wrappers, a transformation the
 * host C optimizer cannot see; keep the injection counters observable. */
static volatile size_t fail_slot_malloc,fail_slot_grow;
void *__real_malloc(size_t size);
void *__wrap_malloc(size_t size) {
  if(fail_slot_malloc && size==fail_slot_malloc){fail_slot_malloc=0;return NULL;}
  return __real_malloc(size);
}
static int late_native_arm,late_native_seen,late_native_failed;
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *ptr,size_t size);
void *__wrap_realloc(void *ptr,size_t size) {
  if(fail_slot_grow&&ptr&&size==fail_slot_grow){fail_slot_grow=0;return NULL;}
  if(late_native_arm&&!ptr&&size==256*sizeof(X64RaLink))late_native_seen=1;
  return __real_realloc(ptr,size);
}
void *__wrap_calloc(size_t count, size_t size) {
  if(late_native_arm&&late_native_seen&&size==sizeof(X64RaIslandNode)){
    late_native_failed=1;late_native_arm=0;return NULL;
  }
  if (fail_words && count == fail_words && size == sizeof(unsigned)) {
    fail_words = 0;
    return NULL;
  }
  if (fail_bytes && count == fail_bytes && size == 1) {
    fail_bytes = 0;
    return NULL;
  }
  return __real_calloc(count, size);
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

static void clobber_simd(void) {
  __asm__ volatile("pxor %%xmm8,%%xmm8; pxor %%xmm9,%%xmm9;"
                   "pxor %%xmm10,%%xmm10; pxor %%xmm11,%%xmm11;"
                   "pxor %%xmm12,%%xmm12; pxor %%xmm13,%%xmm13"
                   ::: "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13");
}

static AirValue vec(AirOp op, unsigned width, unsigned a, unsigned b, unsigned slot) {
  return (AirValue){.op = op, .type = AIR_SVEC, .vec_bytes = width, .a = a, .b = b, .imm = slot};
}

/* The three switch arms on the backedge all need the same simultaneous
 * swaps. Each pair has a different width, competing with a live double.
 * The exit snapshots half the vectors before an opaque clobber and reads
 * the other half afterwards. Verify all bytes, including untouched gaps. */
static void vector_swaps(unsigned pairs, unsigned max_width, int call, int portable) {
  AirValue v[320];
  AirBlock blocks[4];
  AirVar vars[24] = {{AIR_U64, 4}, {AIR_U64, 2}, {AIR_F64, 4}};
  AirCrossSource source[] = {{1, 0, AIR_U64}, {2, 0, AIR_U64}, {3, 0, AIR_F64}};
  AirSwitch sw = {0, 2, 1};
  AirSwitchCase cases[] = {{.key = 1, .block = 1}, {.key = 2, .block = 1}};
  /* Also exercise a genuine critical fallthrough. On the last iteration
   * the switch goes straight to the exit, bypassing the header phis. */
  if (portable) cases[0] = (AirSwitchCase){.key = 0, .block = 2};
  AirCall callee = {0};
  unsigned n = 0, count = 2 * pairs, width[20], read[20];
  v[n++] = V(ARG, 0, 0, 0);
  v[n++] = V(VSET, 0, 0, 0);
  v[n++] = V(ARG, 0, 0, 1);
  v[n++] = V(VSET, 2, 0, 1);
  v[n++] = (AirValue){.op = AIR_ARG, .type = AIR_F64, .imm = 2};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_F64, .a = 4, .imm = 2};
  for (unsigned j = 0; j < count; ++j) {
    unsigned w = portable ? 0 : max_width >> ((j / 2) % (max_width == 64 ? 3 : max_width / 16));
    width[j] = w;
    vars[3 + j] = (AirVar){AIR_SVEC, 4, w};
    unsigned k = n;
    v[n++] = V(IMM, 0, 0, j * 64);
    v[n++] = V(ADD, 2, k, 0);
    v[n++] = vec(portable ? AIR_SVEC_LOAD : AIR_V128_LOAD, w, k + 1, 0, portable ? AIR_U64 : 0);
    v[n++] = vec(AIR_VSET, w, k + 2, 0, 3 + j);
  }
  blocks[0] = (AirBlock){.end = n, .exit = AIR_NEXT};
  unsigned start = n;
  v[n++] = V(VGET, 0, 0, 0);
  blocks[1] = (AirBlock){.start = start, .end = n, .exit = AIR_JNZ, .result = start, .target = 3};
  start = n;
  v[n++] = V(VGET, 0, 0, 1);
  for (unsigned j = 0; j < count; ++j) {
    if (call && j == pairs) {
      unsigned addr = n;
      v[n++] = V(IMM, 0, 0, (uintptr_t)clobber_simd);
      v[n++] = V(CALL, addr, 0, 0);
    }
    read[j] = n;
    v[n++] = vec(AIR_VGET, width[j], 0, 0, 3 + j);
  }
  for (unsigned j = 0; j < count; ++j) {
    unsigned k = n;
    v[n++] = V(IMM, 0, 0, j * 64);
    v[n++] = V(ADD, start, k, 0);
    v[n++] = vec(portable ? AIR_SVEC_STORE : AIR_V128_STORE, width[j], k + 1, read[j],
                 portable ? AIR_U64 : 0);
  }
  v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_F64, .imm = 2};
  blocks[2] = (AirBlock){.start = start, .end = n, .exit = AIR_RET, .result = n - 1};
  start = n;
  for (unsigned j = 0; j < count; ++j)
    v[n++] = vec(AIR_VGET, width[j], 0, 0, 3 + j);
  for (unsigned j = 0; j < count; ++j)
    v[n++] = vec(AIR_VSET, width[j], start + (j ^ 1), 0, 3 + j);
  unsigned k = n;
  v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_F64, .imm = 2};
  v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_F64, .imm = UINT64_C(0x3ff0000000000000)};
  v[n++] = (AirValue){.op = AIR_FADD, .type = AIR_F64, .a = k, .b = k + 1};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_F64, .a = k + 2, .imm = 2};
  v[n++] = V(VGET, 0, 0, 0);
  v[n++] = V(IMM, 0, 0, 1);
  v[n++] = V(SUB, k + 4, k + 5, 0);
  v[n++] = V(VSET, k + 6, 0, 0);
  blocks[3] = (AirBlock){.start = start, .end = n, .exit = AIR_SWITCH, .result = k + 6};
  AirFunction f = {.v = v, .nv = n, .block = blocks, .nb = 4, .vars = vars, .nvars = 3 + count,
                   .is_aot = 1, .argc = 3, .param_f64 = (uint8_t[]){0, 0, 1}, .ret_f64 = 1,
                   .switches = &sw, .nswitches = 1, .switch_cases = cases, .nswitch_cases = 2,
                   .calls = &callee, .ncalls = call, .use_avx = max_width > 16,
                   .target_features = (max_width >= 32 ? AIR_FEATURE_AVX2 : 0) |
                                      (max_width == 64 ? AIR_FEATURE_AVX512F : 0)};
  assert(air_valid(&f));
  AirCrossRequest r = {.source = source, .count = 3, .allocate = 1};
  AirMachineCode mc = {0};
  assert(air_compile_cross_simd(&f, &mc, NULL, NULL, &r));
  assert(r.allocated && r.phis >= count && r.splits >= (portable ? 2 : 3) &&
         r.copies >= (portable ? 2 : 3) * pairs);
  if (count > 14) assert(r.stack);
  else if (!call) assert(!r.stack);
  void *page = mmap(NULL, mc.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  memcpy(page, mc.bytes, mc.size);
  assert(!mprotect(page, mc.size, PROT_READ | PROT_EXEC));
  double (*fn)(uint64_t, unsigned char *, double) = page;
  for (unsigned it = 0; it < 24; ++it) {
    unsigned char data[1281], expected[1281];
    for (unsigned i = 0; i < sizeof data; ++i)
      data[i] = expected[i] = (i * 13 + (i >> 5) + it) & 255;
    if (it & 1)
      for (unsigned j = 0; j < count; ++j)
        memcpy(expected + 1 + j * 64, data + 1 + (j ^ 1) * 64, portable ? max_width : width[j]);
    assert(fn(it, data + 1, 0.25) == it + 0.25);
    assert(!memcmp(data, expected, sizeof data));
  }
  assert(!munmap(page, mc.size));
  air_machine_code_dispose(&mc);
}

/* Exercise the specialized REDUCE directly: the public entry specializes
 * incoming portable SVEC first. Keep the input live for a later store and
 * force a full-width spill across a caller-saved clobber in the second arm. */
static void vector_fold(unsigned w, AirType elem, int lane, int call) {
  AirValue v[] = {V(ARG, 0, 0, 0), V(ARG, 0, 0, 1), vec(AIR_V128_LOAD, w, 0, 0, 0),
                  V(IMM, 0, 0, (uintptr_t)clobber_simd), V(CALL, 3, 0, 0),
                  V(SVEC_REDUCE, 2, 0, elem), vec(AIR_V128_STORE, w, 1, 2, 0)};
  if (!call) v[3] = v[4] = V(NOP, 0, 0, 0);
  v[5].aux = lane;
  AirCall callee = {0};
  AirBlock b = {.end = 7, .exit = AIR_RET, .result = 5};
  AirVar slot = {AIR_SVEC, 0, w};
  AirFunction f = {.v = v, .nv = 7, .block = &b, .nb = 1, .argc = 2,
                   .is_aot = 1, .param_f64 = (uint8_t[]){0, 0}, .vars = &slot, .nvars = 1,
                   .calls = &callee, .ncalls = call, .use_avx = w > 16,
                   .target_features = w == 64 ? AIR_FEATURE_AVX512F : w == 32 ? AIR_FEATURE_AVX2 : 0};
  assert(air_valid(&f) && air_cross_vectors(&f));
  AirValue invalid = v[5];
  invalid.aux = AIR_LANE_MUL;
  assert(!x64_can_reduce(&f, &invalid));
  invalid = v[5];
  invalid.imm = AIR_F32;
  assert(!x64_can_reduce(&f, &invalid));
  invalid.imm = AIR_U8;
  assert(x64_can_reduce(&f, &invalid) == (w < 64 && lane == AIR_LANE_XOR));
  invalid = v[5];
  invalid.type = AIR_F64;
  assert(!x64_can_reduce(&f, &invalid));
  AirFunction disabled = f;
  disabled.target_features = 0;
  disabled.x64_no_sse = w == 16;
  assert(!x64_can_reduce(&disabled, &v[5]));
  AirAllocation a = {0};
  X64Layout l = {0};
  AirOffsets off = {0};
  X64Stream code = {0};
  assert(air_reserve_values(&f, &a));
  air_liveness_block(&f, &a, &b);
  assert(x64_allocate_mode(&f, &a, &l, NULL, 0, (int[]){-1}, 1, NULL));
  assert(x64_verify_allocation(&f, &a, &l));
  assert(call ? a.spill[2] >= 0 : a.reg[2] >= 0);
  assert(x64_generate_mode(&f, &a, &l, &off, &code, 0));
  void *page = mmap(NULL, code.len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  memcpy(page, code.bytes, code.len);
  assert(!mprotect(page, code.len, PROT_READ | PROT_EXEC));
  uint64_t (*fn)(const void *, void *) = page;
  unsigned bytes = air_svec_elem_bytes(elem);
  unsigned char data[65], copy[65];
  unsigned state = 17;
  for (unsigned it = 0; it <= w * 8 + 32; ++it) {
    for (unsigned i = 0; i < w; ++i) {
      state = state * 1664525u + 1013904223u;
      data[1+i] = it < w * 8 ? (i == it / 8 ? 1u << (it % 8) : 0) :
                  it == w * 8 ? 255 : state >> 24;
    }
    uint64_t expected = 0;
    for (unsigned i = 0; i < w; i += bytes) {
      uint64_t value = 0;
      memcpy(&value, data + 1 + i, bytes);
      expected = lane == AIR_LANE_XOR ? expected ^ value : expected + value;
    }
    assert(fn(data + 1, copy + 1) == expected);
    assert(!memcmp(copy + 1, data + 1, w));
  }
  assert(!munmap(page, code.len));
  free(code.bytes);
  free(l.arg_is_reg); free(l.arg_loc); x64_layout_free_plans(&l);
  free(off.value); free(off.end); free(off.block); free(off.blob_refs); free(off.laddr_refs);
  free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);
  air_allocation_segments_dispose(&a);
}

/* Exercise specialization and the public trial, including a source read
 * after REDUCE and a cross-block vector live across an opaque call. */
static void portable_fold(unsigned w, AirType elem, int lane, int call) {
  AirValue v[] = {V(ARG, 0, 0, 0), vec(AIR_SVEC_LOAD, 0, 0, 0, elem),
                  vec(AIR_VSET, 0, 1, 0, 0), V(IMM, 0, 0, (uintptr_t)clobber_simd),
                  V(CALL, 3, 0, 0), V(ARG, 0, 0, 1), vec(AIR_VGET, 0, 0, 0, 0),
                  V(SVEC_REDUCE, 6, 0, elem), vec(AIR_SVEC_STORE, 0, 5, 6, elem)};
  if (!call) v[3] = v[4] = V(NOP, 0, 0, 0);
  v[7].aux = lane;
  if (air_int_signed(elem)) v[7].type = AIR_I64;
  AirBlock blocks[] = {{.end = 3, .exit = AIR_NEXT},
                       {.start = 3, .end = 9, .exit = AIR_RET, .result = 7}};
  AirVar slot = {AIR_SVEC, 2, 0};
  AirCall callee = {0};
  AirFunction f = {.v = v, .nv = 9, .block = blocks, .nb = 2, .vars = &slot, .nvars = 1,
                   .is_aot = 1, .argc = 2, .param_f64 = (uint8_t[]){0, 0},
                   .calls = &callee, .ncalls = call, .use_avx = w > 16,
                   .target_features = w == 64 ? AIR_FEATURE_AVX512F : w == 32 ? AIR_FEATURE_AVX2 : 0};
  assert(air_valid(&f));
  AirTarget targets[] = {AIR_TARGET_X64_SYSV, AIR_TARGET_AARCH64, AIR_TARGET_RV64};
  for (unsigned t = 0; t < 3; ++t) {
    AirFunction lowered, plain;
    assert(air_lower_svec_copy_mode(targets[t], &f, &lowered, 1));
    assert(air_lower_svec_copy(targets[t], &f, &plain));
    int keep = !t && !(elem == AIR_I32 && lane == AIR_LANE_ADD);
    assert(air_has_svec(&lowered) == keep && !air_has_svec(&plain));
    if (keep) {
      assert(!lowered.frame_size && plain.frame_size >= (int)w);
      assert(lowered.v[7].op == AIR_SVEC_REDUCE && x64_can_reduce(&lowered, &lowered.v[7]));
    } else {
      assert(plain.frame_size == lowered.frame_size && plain.nv == lowered.nv);
    }
    air_free_svec_copy(&lowered);
    air_free_svec_copy(&plain);
  }
  if (elem == AIR_I32 && lane == AIR_LANE_XOR) {
    /* A second, non-retained reduction still owns one scratch vector. */
    AirFunction mixed;
    AirValue saved = v[8];
    v[8] = v[7];
    v[8].aux = AIR_LANE_ADD;
    assert(air_lower_svec_copy_mode(AIR_TARGET_X64_SYSV, &f, &mixed, 1));
    assert(mixed.frame_size == (int)w && mixed.v[7].op == AIR_SVEC_REDUCE);
    air_free_svec_copy(&mixed);
    v[8] = saved;
  }
  AirCrossRequest r = {.allocate = 1};
  AirMachineCode mc = {0};
  assert(air_compile_cross_simd(&f, &mc, NULL, NULL, &r));
  assert(r.applied && r.allocated);
  void *page = mmap(NULL, mc.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  memcpy(page, mc.bytes, mc.size);
  assert(!mprotect(page, mc.size, PROT_READ | PROT_EXEC));
  uint64_t (*fn)(const void *, void *) = page;
  unsigned bytes = air_svec_elem_bytes(elem);
  unsigned char data[65], copy[65];
  for (unsigned it = 0; it < 32; ++it) {
    uint64_t expected = 0;
    for (unsigned i = 0; i < w; i += bytes) {
      uint64_t value = 0;
      for (unsigned j = 0; j < bytes; ++j)
        data[1+i+j] = it ? 37*i + 89*j + it*71 + (i == 0) : 255;
      memcpy(&value, data + 1 + i, bytes);
      if (air_int_signed(elem) && bytes < 8 && (value >> (8*bytes - 1)))
        value |= UINT64_MAX << (8*bytes);
      expected = lane == AIR_LANE_XOR ? expected ^ value : expected + value;
    }
    assert(fn(data + 1, copy + 1) == expected);
    assert(!memcmp(copy + 1, data + 1, w));
  }
  assert(!munmap(page, mc.size));
  air_machine_code_dispose(&mc);
}

/* Model allocation boundaries that must prohibit delaying a load. */
static void vector_mem_guards(void) {
  AirValue v[] = {V(ARG, 0, 0, 0), vec(AIR_VGET, 32, 0, 0, 0),
                  vec(AIR_V128_LOAD, 32, 0, 0, 0), vec(AIR_V128_LANE_RR, 32, 1, 2, 4)};
  v[3].aux = AIR_LANE_ADD;
  AirBlock b = {.end = 4};
  AirFunction f = {.v = v, .nv = 4, .target_features = AIR_FEATURE_AVX2};
  AirAllocation a = {.last = (unsigned[]){3, 4, 4, 5}, .reg = (int[]){2, 8, 0, 8},
                     .spill = (int[]){-1, -1, -1, -1}, .move_off = (unsigned[]){0, 0, 0, 0, 1}};
  assert(x64_vec_mem_rhs(&f, &a, &b, 2));
  a.nmoves = 1;
  assert(!x64_vec_mem_rhs(&f, &a, &b, 2));
  a.nmoves = 0;
  a.last[2] = 5; /* additional use */
  assert(!x64_vec_mem_rhs(&f, &a, &b, 2));
  a.last[2] = 4;
  v[3].a = 2; /* both operands */
  assert(!x64_vec_mem_rhs(&f, &a, &b, 2));
  v[3].a = 1;
  v[2].aux = 4; /* widening byte load */
  assert(!x64_vec_mem_rhs(&f, &a, &b, 2));
  v[2].aux = 0;
  v[3].op = AIR_V128_STORE;
  assert(!x64_vec_mem_rhs(&f, &a, &b, 2));
  v[3].op = AIR_V128_LANE_RR;
  a.reg[0] = -1;
  assert(!x64_vec_mem_rhs(&f, &a, &b, 2));
  a.reg[0] = 2;
  a.reg[1] = -1;
  assert(!x64_vec_mem_rhs(&f, &a, &b, 2));
  a.reg[1] = 8;
  f.target_features = 0;
  assert(!x64_vec_mem_rhs(&f, &a, &b, 2));
  v[1].vec_bytes = v[2].vec_bytes = v[3].vec_bytes = 16;
  assert(!x64_vec_mem_rhs(&f, &a, &b, 2));
}

static void vector_fallback(void) {
  AirValue v[] = {V(ARG, 0, 0, 0), vec(AIR_V128_LOAD, 16, 0, 0, 0),
                  vec(AIR_VSET, 16, 1, 0, 0), V(ARG, 0, 0, 0),
                  vec(AIR_VGET, 16, 0, 0, 0), V(IMM, 0, 0, 16), V(ADD, 3, 5, 0),
                  vec(AIR_V128_STORE, 16, 6, 4, 0), V(IMM, 0, 0, 0)};
  AirBlock b[] = {{.end = 3, .exit = AIR_NEXT},
                  {.start = 3, .end = 9, .exit = AIR_RET, .result = 8}};
  AirVar slot = {AIR_SVEC, 2, 16};
  AirFunction input = {.v = v, .nv = 9, .block = b, .nb = 2, .vars = &slot, .nvars = 1,
                       .is_aot = 1, .argc = 1, .param_f64 = (uint8_t[]){0}};
  AirCrossRequest r = {.allocate = 1};
  AirMachineCode ref = {0}, out = {0};
  AirFunction f;
  assert(air_function_clone(&input, &f));
  assert(air_compile_cross(&f, &ref, NULL, NULL, &r) && !r.applied);
  air_function_free(&f);
  /* Fail during x64ra prepare (before lowering), then during x64ra shape (after lowering). */
  size_t words[] = {input.nv + 1, input.nv + 1 + input.nvars + X64_FRAME_WORDS + 2 * input.nv + 16 + 1};
  for (unsigned i = 0; i < 2; ++i) {
    assert(air_function_clone(&input, &f));
    fail_words = words[i];
    assert(air_compile_cross_simd(&f, &out, NULL, NULL, &r));
    assert(!fail_words && !r.applied && !r.allocated && !r.ranges);
    assert(out.size == ref.size && !memcmp(out.bytes, ref.bytes, out.size));
    air_machine_code_dispose(&out);
    air_function_free(&f);
  }
  air_machine_code_dispose(&ref);
  AirCross x = {0};
  slot.vec_bytes = 32;
  assert(!air_cross_build_mode(&x, &input, &r, 1));
  air_cross_free(&x);
  for (unsigned w = 16; w <= 64; w *= 2) {
    slot.vec_bytes = v[1].vec_bytes = v[2].vec_bytes = v[4].vec_bytes = v[7].vec_bytes = w;
    input.x64_no_sse = w == 16;
    assert(!air_cross_build_mode(&x, &input, &r, 1));
    air_cross_free(&x);
    assert(!air_compile_cross_simd(&input, &out, NULL, NULL, &r));
    assert(!out.bytes && !r.applied);
  }
}

static __attribute__((noinline)) void loan_clobber_call(void){
  __asm__ volatile("xor %%r11,%%r11; xor %%r10,%%r10; xor %%r9,%%r9; xor %%r8,%%r8; xor %%rdi,%%rdi; xor %%rsi,%%rsi; xor %%eax,%%eax; xor %%edx,%%edx; xor %%ecx,%%ecx; pxor %%xmm8,%%xmm8" ::: "cc","r11","r10","r8","r9","rdi","rsi","rax","rcx","rdx","xmm8");
}

static inline unsigned reg_emit_v(AirValue *v, unsigned *n, AirOp op,
                                  unsigned a, unsigned b, uint64_t imm) {
  unsigned id = (*n)++;
  v[id] = (AirValue){.op = op, .type = AIR_U64, .a = a, .b = b, .imm = imm};
  return id;
}

/* Profile-weighted regional live-range splitting around a cold call under x64ra. */
static void var_regional_cold_call_split(void) {
  AirValue v[512];
  AirBlock b[6];
  AirVar slots[9];
  unsigned n = 0, start = 0;
  enum { NV = 9 };
  for (unsigned j = 0; j < NV; ++j) slots[j] = (AirVar){AIR_U64, 16};
#define ADD(OP, A, B, I) reg_emit_v(v, &n, AIR_##OP, (A), (B), (I))
#define GET(S) ADD(VGET, 0, 0, S)
#define SET(S, X) ADD(VSET, X, 0, S)
#define IMM(X) ADD(IMM, 0, 0, X)
  AirCall call = {0};
  unsigned a0 = ADD(ARG, 0, 0, 0), a1 = ADD(ARG, 0, 0, 1), a2 = ADD(ARG, 0, 0, 2);
  SET(0, a0); SET(1, a1); SET(2, a2);
  for (unsigned j = 0; j < 6; ++j)
    SET(3 + j, ADD(ADD, a1, IMM(j * 19 + 3), 0));
  b[0] = (AirBlock){.start = start, .end = n, .exit = AIR_NEXT}; start = n;
  unsigned gi = GET(0);
  b[1] = (AirBlock){.start = start, .end = n, .exit = AIR_JNZ, .result = gi, .target = 3}; start = n;
  unsigned res = GET(2);
  for (unsigned j = 0; j < 6; ++j) res = ADD(ADD, res, GET(3 + j), 0);
  b[2] = (AirBlock){.start = start, .end = n, .exit = AIR_RET, .result = res}; start = n;
  unsigned acc = GET(2);
  for (unsigned j = 0; j < 6; ++j) {
    unsigned xj = GET(3 + j);
    acc = ADD(ADD, acc, ADD(XOR, ADD(MUL, xj, IMM(j + 5), 0), xj, 0), 0);
  }
  acc = ADD(ADD, acc, GET(8), 0);
  acc = ADD(XOR, acc, GET(8), 0);
  SET(2, acc);
  unsigned cond = ADD(AND, GET(0), IMM(15), 0);
  b[3] = (AirBlock){.start = start, .end = n, .exit = AIR_JNZ, .result = cond, .target = 5}; start = n;
  ADD(CALL, IMM((uintptr_t)loan_clobber_call), 0, 0);
  SET(8, ADD(ADD, GET(8), IMM(11), 0));
  b[4] = (AirBlock){.start = start, .end = n, .exit = AIR_NEXT}; start = n;
  unsigned a2v = GET(2);
  a2v = ADD(ADD, a2v, GET(8), 0);
  a2v = ADD(XOR, a2v, GET(8), 0);
  SET(2, a2v);
  SET(0, ADD(SUB, GET(0), IMM(1), 0));
  b[5] = (AirBlock){.start = start, .end = n, .exit = AIR_JMP, .target = 1};

  uint32_t pgo_counts[6] = {10, 10000, 10, 9990, 40, 9990};
  AirFunction input = {.is_aot = 1, .block = b, .nb = 6, .calls = &call, .ncalls = 1,
                       .v = v, .nv = n, .vars = slots, .nvars = NV,
                       .argc = 3, .param_f64 = (uint8_t[]){0, 0, 0},
                       .block_counts = pgo_counts};
  assert(air_valid(&input));

  AirMachineCode mc[3] = {0};
  for (unsigned mode = 0; mode < 3; ++mode) {
    /* mode 0: explicit policy OFF (overrides env=1);
     * mode 1: explicit policy ON (overrides env=0);
     * mode 2: policy OFF + env=0 (must match mode 0 byte-for-byte). */
    assert(!setenv("AIR_REGIONAL_SPLIT", mode == 0 ? "1" : "0", 1));
    assert(!setenv("AIR_CROSS_SSA_LOOP_LOANS", "0", 1));
    AirFunction f = {0};
    assert(air_function_clone(&input, &f));
    f.block_counts = pgo_counts;
    AirFeatures feats = {0};
    assert(air_features_set(&feats, AIR_OPT_FEATURE_REGIONAL_SPLIT, mode == 1));
    assert(air_features_set(&feats, AIR_OPT_FEATURE_CROSS_LOOP_LOANS, 0));
    air_function_set_features(&f, feats);
    assert(air_compile(AIR_TARGET_X64_SYSV, &f, &mc[mode]));
    void *page = mmap(NULL, mc[mode].size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(page != MAP_FAILED);
    memcpy(page, mc[mode].bytes, mc[mode].size);
    assert(!mprotect(page, mc[mode].size, PROT_READ | PROT_EXEC));
    uint64_t (*fn)(uint64_t, uint64_t, uint64_t) = page;
    for (unsigned ntry = 0; ntry < 64; ++ntry) {
      uint64_t seed = UINT64_C(0x6c62272e07bb0142) * (ntry + 1);
      uint64_t init_acc = UINT64_C(0xfeedface12345678) ^ ntry;
      uint64_t vals[6];
      for (unsigned j = 0; j < 6; ++j) vals[j] = seed + (j * 19 + 3);
      uint64_t exp_acc = init_acc;
      for (uint64_t i = ntry; i != 0; --i) {
        for (unsigned j = 0; j < 6; ++j)
          exp_acc += (vals[j] * (j + 5)) ^ vals[j];
        exp_acc = (exp_acc + vals[5]) ^ vals[5];
        if ((i & 15) == 0) vals[5] += 11;
        exp_acc = (exp_acc + vals[5]) ^ vals[5];
      }
      uint64_t expected = exp_acc;
      for (unsigned j = 0; j < 6; ++j) expected += vals[j];
      assert(fn(ntry, seed, init_acc) == expected);
    }
    assert(!munmap(page, mc[mode].size));
    f.block_counts = NULL;
    air_function_free(&f);
  }
  /* Policy OFF with env=1 must match Policy OFF with env=0 byte-for-byte. */
  assert(mc[0].size == mc[2].size && !memcmp(mc[0].bytes, mc[2].bytes, mc[0].size));
  /* Legacy x64_region_split.h is retired (subsumed by x64ra); verify x64ra
   * allocates and executes this exact PGO cold-call loop cleanly. */
  {
    AirFunction fx = {0};
    assert(air_function_clone(&input, &fx));
    fx.block_counts = pgo_counts;
    AirCrossSource xsrc[NV];
    for (unsigned j = 0; j < NV; ++j)
      xsrc[j] = (AirCrossSource){.cir = j + 1, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1};
    AirCrossRequest xreq = {.source = xsrc, .count = NV, .allocate = 1, .native_scalar_residency = 1};
    AirMachineCode xmc = {0};
    AirCompileError xerr = {0};
    assert(air_compile_cross(&fx, &xmc, NULL, &xerr, &xreq));
    assert(xreq.applied && xreq.allocated && xmc.size > 0);
    void *page = mmap(NULL, xmc.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(page != MAP_FAILED);
    memcpy(page, xmc.bytes, xmc.size);
    assert(!mprotect(page, xmc.size, PROT_READ | PROT_EXEC));
    uint64_t (*fn)(uint64_t, uint64_t, uint64_t) = page;
    for (unsigned ntry = 0; ntry < 64; ++ntry) {
      uint64_t seed = UINT64_C(0x6c62272e07bb0142) * (ntry + 1);
      uint64_t init_acc = UINT64_C(0xfeedface12345678) ^ ntry;
      uint64_t vals[6];
      for (unsigned j = 0; j < 6; ++j) vals[j] = seed + (j * 19 + 3);
      uint64_t exp_acc = init_acc;
      for (uint64_t i = ntry; i != 0; --i) {
        for (unsigned j = 0; j < 6; ++j)
          exp_acc += (vals[j] * (j + 5)) ^ vals[j];
        exp_acc = (exp_acc + vals[5]) ^ vals[5];
        if ((i & 15) == 0) vals[5] += 11;
        exp_acc = (exp_acc + vals[5]) ^ vals[5];
      }
      uint64_t expected = exp_acc;
      for (unsigned j = 0; j < 6; ++j) expected += vals[j];
      assert(fn(ntry, seed, init_acc) == expected);
    }
    assert(!munmap(page, xmc.size));
    air_machine_code_dispose(&xmc);
    fx.block_counts = NULL;
    air_function_free(&fx);
  }
  for (unsigned mode = 0; mode < 3; ++mode) air_machine_code_dispose(&mc[mode]);
  unsetenv("AIR_REGIONAL_SPLIT");
  unsetenv("AIR_CROSS_SSA_LOOP_LOANS");
#undef ADD
#undef GET
#undef SET
#undef IMM
}

/* Real cyclic CFG: seed with an all-path block-entry reload when the
 * outside predecessor branches; alternatively mirror a nonself phi source
 * and carry it around the self-input latch. Mutate the establishing facts. */
static void selected_interval_contract(void){
  AirValue val[]={V(ARG,0,0,0),V(NOP,0,0,0),V(ADD,0,0,0)};AirBlock b={.end=3};
  AirFunction f={.v=val,.nv=3,.block=&b,.nb=1};unsigned pb[3]={0},map[]={2,0,0},root[]={1,0,0},last[]={3,0,3};
  unsigned read[]={3,0,0};AirAllocation a={.last=last};X64RaObj obj[3]={0};
  obj[2]=(X64RaObj){.kind=7,.parent=1,.color=1,.slot=-1};X64RaOperand event={0,2,2,1,0};
  X64Ra p={.pb=pb,.map=map,.canonical=root,.read_end=read,.operand=&event,.noperand=1,.bank={.n=2,.obj=obj}};
  assert(x64ra_seg(&p.bank,2,0,9)&&x64ra_machine_places(&p,&f,&a));int r,slot;
  assert(x64ra_location_at(&p,0,2,0,&r,&slot)==1&&r==1&&slot==-1);
  assert(x64ra_location_at(&p,0,3,2,&r,&slot)<0);
  event.phase=3;assert(!x64ra_machine_places(&p,&f,&a));event.phase=1;
  obj[2].parent=2;assert(!x64ra_machine_places(&p,&f,&a));obj[2].parent=1;
  obj[2].color=-1;assert(x64ra_location_at(&p,0,2,0,&r,&slot)<0);
  free(p.view_end);free(p.bank.seg);
}
/* Force actual layout admission with a fresh selected call-record epoch.
 * The callback stops before physical placement, after checking eligibility
 * parity and whether optional plan allocation succeeded. */
typedef struct { int expect, entered; } CallMoverCheck;
static int check_call_mover(void *ctx,const AirFunction *f,AirAllocation *a,X64Layout *L){
  CallMoverCheck *check=ctx;(void)a;
  assert((L->call_mover!=NULL)==check->expect);
  if(check->expect)assert(!L->call_mover[0]);
  for(unsigned pass=0;pass<3;pass++)for(unsigned j=0;j<f->ncalls;j++){
    const AirCall *c=f->calls+j;int ref=x64_parallel_call_prove(f,L,c);
    assert(x64_parallel_call_ok(f,L,c)==ref);
    if(check->expect)assert(L->call_mover[j]==1+ref);
  }
  check->entered++;return 0;
}
static void optional_call_mover_layout(unsigned n,int fail,int enabled,int pinned){
  AirCall calls[64]={0};AirCallArg args[64]={0};
  AirValue v[]={V(IMM,0,0,7)};AirBlock b={.end=1,.exit=AIR_RET};
  AirFunction f={.v=v,.nv=1,.block=&b,.nb=1,.calls=calls,.ncalls=n,.call_args=args,.ncall_args=n};
  for(unsigned i=0;i<n;i++){
    calls[i].nargs=1;calls[i].arg_start=i;
    switch(i%8){
      case 1:args[i].is_f64=1;break;
      case 2:args[i].on_stack.size=8;break;
      case 3:calls[i].sysv_ret_abi=AIR_ABI_X87;break;
      case 4:calls[i].is_vararg=1;calls[i].x64_ms_abi=1;break;
      case 5:calls[i].is_vararg=1;calls[i].x64_tls_gd=1;break;
      case 6:calls[i].musttail=1;break;
      case 7:calls[i].is_sibling_tail=1;break;
    }
  }
  if(pinned){f.npins=1;f.pin_regs[0]=14;}
  X64Layout L={0};AirAllocation a={0};CallMoverCheck check={.expect=enabled&&!fail};
  X64RaBinding res={.ctx=&check,.assign=check_call_mover};X64Holes holes={.residency=&res};
  assert(air_reserve_values(&f,&a));air_liveness_block(&f,&a,&b);
  assert(!setenv("AIR_X64_CALL_MOVER_PLAN",enabled?"1":"0",1));
  if(fail)fail_bytes=33;
  assert(!x64_allocate_mode(&f,&a,&L,NULL,0,NULL,0,&holes));
  assert(check.entered==1&&!fail_bytes);
  free(L.arg_is_reg);free(L.arg_loc);x64_layout_free_plans(&L);assert(!L.call_mover);
  free(a.last);free(a.reg);free(a.spill);free(a.var_reg);free(a.var_slot);air_allocation_segments_dispose(&a);
}
static void optional_call_mover_plan(void){
  const char *old=getenv("AIR_X64_CALL_MOVER_PLAN");char *saved=old?strdup(old):NULL;
  for(unsigned mode=0;mode<2;mode++)for(unsigned pin=0;pin<2;pin++){
    optional_call_mover_layout(1,0,mode,pin);optional_call_mover_layout(32,0,mode,pin);
    optional_call_mover_layout(33,0,mode,pin);optional_call_mover_layout(64,0,mode,pin);
  }
  optional_call_mover_layout(33,1,1,0);
  if(saved){assert(!setenv("AIR_X64_CALL_MOVER_PLAN",saved,1));free(saved);}
  else assert(!unsetenv("AIR_X64_CALL_MOVER_PLAN"));
}
static void selected_call_lanes(void){
  AirValue val[]={V(ARG,0,0,0),V(ARG,0,0,1),V(CALL,0,0,0)};
  AirBlock bb={.end=3,.exit=AIR_TRAP};AirCallArg args[]={{.val=0},{.val=0}};
  unsigned pb[3]={0},last[]={3,3,3},map[]={1,2,0},edge[3]={0},freq[]={1};int sp[]={-1,-1,-1};
  AirAllocation a={.last=last,.spill=sp};X64Layout L={0};L.abi.n_int_args=2;L.abi.int_args[0]=7;L.abi.int_args[1]=6;
  for(unsigned mode=0;mode<2;mode++)for(unsigned test=0;test<6;test++){
    L.call_mover=mode?L.call_mover_inline:NULL;L.call_mover_inline[0]=0;
    AirCall c={.is_short=1,.nargs=2,.has_vargc_val=1,.vargc_val=1,.is_vararg=!test};
    if(test==1)c.x64_ms_abi=1;if(test==2)c.x64_tls_gd=1;if(test==3)c.x64_preserve_none=1;
    if(test==4)c.is_sibling_tail=1;if(test==5)c.musttail=1;
    AirFunction f={.block=&bb,.nb=1,.v=val,.nv=3,.calls=&c,.ncalls=1,.call_args=args};
    uint8_t skip[3]={0},er[3]={0};
    unsigned rd[3]={0},re[3]={0},ru[3]={0};X64RaObj obj[3]={0};
    X64Ra p={.pb=pb,.freq_at=freq,.map=map,.bind={.skip=skip},.edge_of=edge,
       .read_count=rd,.read_end=re,.read_units=ru,.edge_read=er,.bank={.n=2,.obj=obj}};
    assert(x64ra_record_reads(&p,&f,&a,&L)&&p.noperand==3);
    /* Hidden count captured before positional shuffle, not an ordinary
     * argument. Equal repeated positional sources still have two lanes. */
    assert(p.operand[0].producer==1&&!p.operand[0].lane&&p.operand[1].producer==0&&p.operand[2].producer==0);
    assert(p.operand[1].lane==(test?0:8)&&p.operand[2].lane==(test?0:7));free(p.operand);
    if(mode)assert(L.call_mover[0]==1+!!x64_parallel_call_prove(&f,&L,&c));
  }
}
static void selected_transfer_contract(void){
  selected_call_lanes();
  AirVar var={.type=AIR_U64};AirValue v[]={V(VGET,0,0,0),V(ADD,0,0,0),V(NOP,0,0,0),
    V(VSET,1,0,0),V(NOP,0,0,0),V(ADD,1,1,0)};
  AirBlock bb={.end=6};AirFunction f={.vars=&var,.nvars=1,.v=v,.nv=6,.block=&bb,.nb=1};
  AirCrossValue cv[3]={[1]={.type=AIR_U64,.root=1}};AirCross x={.value=cv,.max_id=1};AirCrossLower l={0};
  X64Layout L={0};unsigned pb[6]={0},last[]={2,6,0,4,0,6},rend[]={2,6,0,0,0,0},map[]={2,1,0,0,0,0},
    homes[]={2},c[]={0,1,0},def[]={0,1,0},which[]={0,2,0},start[]={0,5,0},freq[]={1},writes[6]={0},proof[6]={0};
  int spill[]={-1,-1,-1,-1,-1,-1};unsigned edge[6]={0};uint8_t ed[6]={0},skip[]={1,0,0,0,0,0};
  AirAllocation a={.last=last,.spill=spill};X64RaObj obj[3]={[1]={.benefit=4},[2]={.kind=1,.benefit=5}};
  X64Ra p={.x=&x,.l=&l,.var=homes,.pb=pb,.freq_at=freq,.count=c,.which=which,.def=def,.start=start,.read_end=rend,
    .edge_of=edge,.edge_read=ed,.bank={.obj=obj,.n=2},.bind={.skip=skip},.map=map,.write_seg=writes,.transfer_src=proof};
  assert(x64ra_seg(&p.bank,2,0,5)&&x64ra_seg(&p.bank,2,13,16)&&x64ra_seg(&p.bank,1,5,21));
  writes[3]=2;assert(x64ra_affinity(&p.bank,1,2,1));
  /* An old observation in the destination's hole prevents early definition. */
  p.bank.seg[1].end=6;assert(x64ra_bind_definitions(&p,&f,&a,&L)&&!p.ntransfer);p.bank.seg[1].end=5;
  assert(x64ra_bind_definitions(&p,&f,&a,&L)&&p.ntransfer==1&&skip[3]&&map[1]==2&&!p.bank.nlink);
  assert(p.bank.seg[2].start==5&&p.bank.seg[2].end==21&&obj[2].benefit==6);
  p.canonical=map;assert(x64ra_verify_definitions(&p,&f,&a,&L));
  v[2]=V(VGET,0,0,0);last[2]=3;assert(!x64ra_verify_definitions(&p,&f,&a,&L));v[2]=V(NOP,0,0,0);last[2]=0;
  v[4]=V(VSET,0,0,0);last[4]=5;assert(!x64ra_verify_definitions(&p,&f,&a,&L));v[4]=V(NOP,0,0,0);last[4]=0;
  cv[1].home=1;assert(!x64ra_verify_definitions(&p,&f,&a,&L));cv[1].home=0;
  v[3].aux=1;assert(!x64ra_verify_definitions(&p,&f,&a,&L));v[3].aux=0;
  p.ntransfer=0;proof[3]=0;assert(!x64ra_verify_definitions(&p,&f,&a,&L));p.ntransfer=proof[3]=1;
  skip[3]=0;assert(!x64ra_verify_definitions(&p,&f,&a,&L));free(p.bank.seg);free(p.bank.link);
}
static void selected_choice_contracts(void){
  AirValue val[]={V(ARG,0,0,0),V(ARG,0,0,1),V(ADD,0,1,0),V(ADD,0,1,0),
    V(NOP,0,0,0),V(NOP,0,0,0),V(MEMCPY_SMALL,2,3,8)};
  AirBlock bb={.end=7};AirFunction f={.block=&bb,.nb=1,.v=val,.nv=7};
  for(unsigned test=0;test<3;test++){
    unsigned last[]={4,4,7,7,0,0,7};int spill[]={-1,-1,-1,-1,-1,-1,-1};
    uint16_t use[]={2,2,1,1,0,0,0};AirAllocation a={.last=last,.spill=spill};
    X64RaBinding binding={0};X64Holes holes={.residency=&binding};X64Layout L={.holes=&holes};
    unsigned nk=0,left=2,right=3;X64RaAddrChoice *q=NULL;
    X64AddrPlan x={.at=6,.base=0,.index=1,.scale=0,.slot=0},y=x;y.slot=1;y.disp=8;
    x64ra_addr_choose(&f,&a,&L,&bb,use,NULL,NULL,&x,1,&left,1,&q,&nk);
    if(!test)x64ra_addr_choose(&f,&a,&L,&bb,use,NULL,NULL,&y,1,&right,1,&q,&nk);
    assert(nk==(test?1u:2u)&&!L.n_addr_plans&&a.last[2]&&a.last[3]);
    if(test){
      /* A later, independently chosen machine use extends the common
       * leaf. Its second input must not be killed by a stale alternative. */
      X64AddrPlan chosen={.at=5,.base=0,.index=test==1?X64_ADDR_NONE:2};
      assert(x64_addr_plan_push(&L,chosen));air_mark_use(&a,0,7);
    }
    x64ra_addr_complete(&f,&a,&L,&bb,use,NULL,NULL,q,nk,0);
    if(!test)assert(!last[2]&&!last[3]&&L.n_addr_plans==2&&last[0]==7&&last[1]==7);
    else if(test==1)assert(!last[2]&&last[3]&&L.n_addr_plans==2);
    else assert(last[2]&&last[3]&&L.n_addr_plans==1);
    free(q);free(L.addr_plans);
  }
  X64RaObj obj[6]={0};X64RaBank bank={.n=5,.obj=obj};unsigned alias[]={0,4,4,0,0,0};
  assert(x64ra_affinity(&bank,1,3,7)&&x64ra_affinity(&bank,2,3,11)&&x64ra_affinity(&bank,1,4,21));
  assert(x64ra_rebind_links(&bank,alias)&&!obj[1].degree&&!obj[2].degree&&x64ra_pair_weight(&bank,3,4)==18&&!x64ra_pair_weight(&bank,4,4));
  free(bank.link);
  AirVar av={.type=AIR_U64};AirValue sv[]={V(ARG,0,0,0),V(VSET,0,0,0)};
  AirFunction ff={.vars=&av,.nvars=1,.v=sv,.nv=2};X64Layout L={0};assert(x64ra_dying(&ff,0,1,&L)==1);
  sv[1].aux=1;assert(x64ra_dying(&ff,0,1,&L)==3);sv[1].aux=0;av.type=AIR_F64;assert(x64ra_dying(&ff,0,1,&L)==3);
}
static void cyclic_native_contract(int phi){
  AirValue val[]={V(IMM,0,0,7),V(VSET,0,0,0),V(VGET,0,0,0),V(ADD,2,2,0),
    V(VGET,0,0,0),V(ADD,4,4,0),V(IMM,0,0,0)};
  AirBlock bb[]={{.end=2,.exit=phi?AIR_JMP:AIR_JNZ,.target=phi?1u:3u,.result=0},
    {.start=2,.end=4,.exit=AIR_JNZ,.target=3,.result=3},
    {.start=4,.end=6,.exit=AIR_JMP,.target=1},{.start=6,.end=7,.exit=AIR_RET,.result=6}};
  AirVar av={.type=AIR_U64};AirFunction f={.block=bb,.nb=4,.v=val,.nv=7,.vars=&av,.nvars=1};
  unsigned block[]={0,1,2,3},split[8]={0},xedge[8]={0},ord[8]={0},orig[8]={0},head[4]={0};
  AirCrossInput in[2]={0};AirCrossPhi ph[2]={[1]={.id=2,.block=1,.count=2}};
  AirCrossValue vals[3]={[1]={.root=1},[2]={.block=phi?1u:0u,.root=2,.home=1,.phi=!!phi}};
  AirCrossRequest req={0};AirCross x={.f=&f,.request=&req,.max_id=2,.head=head,.input=in,.ni=2,.value=vals,
    .phi=ph,.np=!!phi,.edge=xedge};AirFlow *g=&x.graph;assert(air_flow_build(&f,g,NULL,0)&&air_flow_index(g));
  uint8_t depth[]={0,1,1,0},header[]={0,1,0,0},back[8]={0},skip[]={0,1,1,0,1,0,0};
  unsigned pos[4];memcpy(pos,g->roff,sizeof pos);
  X64RaSite site[4]={0};X64RaEdge edge[1];unsigned exit=0;
  for(unsigned b=0;b<4;b++)for(unsigned e=g->off[b];e<g->off[b+1];e++){
    unsigned t=g->to[e],k=pos[t]++,o=k-g->roff[t];orig[k]=e+1;xedge[k]=e;ord[e]=o;
    if(t==1){in[o]=(AirCrossInput){.value=b?2u:1u,.pred=b,.edge=e};if(b)back[e]=1;}
    if(g->off[b+1]==g->off[b]+1){site[b]=(X64RaSite){.edge=e+1,.ord=o};if(!b)exit=e;}
  }
  if(phi){head[1]=1;site[0].row=1;edge[0]=(X64RaEdge){exit,ord[exit],0,1,0,2};}
  unsigned pb[]={0,0,1,1,2,2,3},map[]={0,0,2,0,2,0,0},reads[]={0,0,2,0,2,0,0},last[]={2,2,4,5,6,6,8};
  unsigned end[]={0,0,4,0,6,0,0},units[]={0,0,4,0,4,0,0},index[4]={0},length[4]={0},ii[4]={0},il[4]={0};
  unsigned var[]={2},freq[]={128,8192,7168,128},def[24]={0},which[24]={0},uses[24]={0},pr[24]={0},eo[7]={0};
  uint8_t er[7]={0},only[24]={0},required[24]={0},demand[]={0,0,1};
  AirCrossLower l={.block_map=block,.split_map=split,.nlocations=1};
  X64RaObj obj[24]={0};obj[2]=(X64RaObj){.color=-1,.slot=4};
  X64Ra p={.x=&x,.l=&l,.freq={.depth=depth,.back=back,.header=header},.pb=pb,.map=map,.freq_at=freq,
    .edge=edge,.ne=!!phi,.site=site,.original_edge=orig,.ordinal=ord,.roff=g->roff,.from=g->from,.shape_cap=24,
    .read_count=reads,.read_end=end,.read_units=units,.edge_read=er,.edge_of=eo,.var=var,.def=def,.which=which,
    .uses=uses,.only_region=only,.loop_required=required,.selected_demand=demand,.phi_region=pr,
    .bank={.n=2,.obj=obj,.budget=50000},.bind={.skip=skip,.index=index,.length=length,.in_index=ii,.in_length=il}};
  X64Layout L={.tmp0=0,.tmp1=10,.tmp2=11};AirAllocation a={.last=last};
  if(phi)eo[0]=eo[1]=1; /* same mandatory edge-row witness as lowering */
  if(phi==2)freq[0]=65536; /* measured hot pred makes whole-block reload cheaper */
  for(unsigned b=phi?1:0;b<=2;b++)assert(x64ra_seg(&p.bank,2,x64ra_at(b,bb[b].start),x64ra_endpos(&f,b)));
  assert(x64ra_carriers(&p,&f,&a,&L)&&p.loop_pieces==1&&p.loop_reads==2&&p.loop_entries==1);
  assert(map[2]==map[4]&&x64ra_verify_carriers(&p,&f,&a));
  if(phi){unsigned v=in[0].value;in[0].value=2;assert(!x64ra_verify_carriers(&p,&f,&a));in[0].value=v;}
  else{unsigned z=site[1].reload;site[1].reload=0;assert(!x64ra_verify_carriers(&p,&f,&a));site[1].reload=z;}
  assert(x64ra_verify_carriers(&p,&f,&a));
  if(phi==2){
    assert(site[1].reload&&!site[0].head);unsigned row=site[0].row;site[0].row=0;
    assert(!x64ra_verify_carriers(&p,&f,&a));site[0].row=row;
    unsigned hi=edge[0].hi;edge[0].hi=1;assert(!x64ra_verify_carriers(&p,&f,&a));edge[0].hi=hi;
    assert(x64ra_verify_carriers(&p,&f,&a));
  }
  if(phi==1){unsigned h=site[0].head,source=p.cut[h].source;p.cut[h].source=0;
    assert(!x64ra_resolve(&p,&f,&L));p.cut[h].source=source;
    free(p.entry_head);free(p.entry_mark);free(p.entry_next);}
  assert(x64ra_resolve(&p,&f,&L));
  if(phi==1){assert(index[0]&&length[0]==2&&!ii[1]);}
  else {if(phi)assert(index[0]&&length[0]==1);else assert(!index[0]);assert(ii[1]&&il[1]==1&&p.bind.steps[ii[1]-1].src.kind==X64_RA_SLOT);}
  free(p.cut);free(p.proof);free(p.bank.seg);free(p.bank.prices);free(p.bind.steps);
  free(p.entry_head);free(p.entry_mark);free(p.entry_next);air_flow_free(g);
}
static void placed_native_branches(void){
  AirBlock bb[4]={0};AirFunction f={.block=bb,.nb=4};uint8_t code[256],copy[256];
  X64Stream s={.bytes=code,.len=200,.cap=sizeof code};
  unsigned block[]={0,10,134,132},end[]={0,10,134,132};
  X64BlobRef blob={.site=40};X64LabelRef lab={.site=24,.target_block=2};
  AirOffsets off={.block=block,.end=end,.blob_refs=&blob,.nblob_refs=1,.laddr_refs=&lab,.nladdr_refs=1};
  X64FpPool pool={.refs=1,.site={168}};
  X64PgoFixup p[]={{1,2},{11,3},{128,0}};
  memset(code,0x90,sizeof code);code[0]=code[10]=0xe9;code[126]=0x0f;code[127]=0x85;
  assert(x64_patch_rel32(&s,1,129)&&x64_patch_rel32(&s,11,117)&&x64_patch_rel32(&s,128,-132));
  memcpy(copy,code,sizeof code);
  /* A relocation or an external CFG target in a machine instruction is
   * not an editable image. Veto must be atomic, including the metadata. */
  blob.site=2;assert(x64ra_finalize_branches(&f,&off,&s,&pool,p,3,0)&&s.len==200&&!memcmp(code,copy,200));blob.site=40;
  p[0].target=1;assert(x64ra_finalize_branches(&f,&off,&s,&pool,p,3,0)&&s.len==200&&!memcmp(code,copy,200));p[0].target=2;
  /* Independent old/new mapping; the backward branch fits the signed limit.
   * Shortening the inner edges makes the first forward jump fit. */
  block[3]=132;assert(x64_patch_rel32(&s,11,117));end[3]=132;
  assert(x64ra_finalize_branches(&f,&off,&s,&pool,p,3,0));
  assert(s.len==190&&block[2]==124&&block[1]==7&&block[3]==122);
  assert(code[0]==0xeb&&code[1]==122&&code[7]==0xeb&&(unsigned)code[8]+9u==block[3]);
  assert(code[120]==0x75&&(int8_t)code[121]==-122&&blob.site==34&&lab.site==18&&pool.site[0]==158);
  /* Exact signed endpoints, one outside in both directions. */
  for(int backwards=0;backwards<2;backwards++)for(int outside=0;outside<2;outside++){
    memset(code,0x90,sizeof code);s.len=240;unsigned st=backwards?126u+outside:0u,to=backwards?0u:132u+outside;
    code[st]=0xe9;p[0]=(X64PgoFixup){st+1,1};block[0]=end[0]=st;block[1]=end[1]=to;
    f.nb=2;pool.refs=0;off.nblob_refs=off.nladdr_refs=0;assert(x64_patch_rel32(&s,st+1,(int32_t)to-(int32_t)st-5));
    assert(x64ra_finalize_branches(&f,&off,&s,&pool,p,1,0));
    if(outside)assert(s.len==240&&code[st]==0xe9);
    else assert(s.len==237&&code[st]==0xeb&&(int8_t)code[st+1]==(backwards?-128:127));
  }
}
static void selected_reload_ledger(void){
  AirValue v[]={V(VGET,0,0,0),V(ARG,0,0,0),V(IMM,0,0,3),V(SHL,1,2,0),V(ADD,0,3,0),
    V(LOAD,4,0,0),V(LOAD,4,0,0),V(VSET,1,0,0),V(VGET,0,0,0),V(ADD,8,3,0),V(LOAD,9,0,0),V(LOAD,9,0,0)};
  AirBlock bb={.end=12,.exit=AIR_RET,.result=11};
  AirFunction f={.block=&bb,.nb=1,.v=v,.nv=12};
  unsigned last[12]={7,12,0,0,0,6,7,8,12,0,11,13};
  int spill[12];for(unsigned i=0;i<12;i++)spill[i]=-1;spill[3]=X64_SCALED_ADDRESS;
  spill[4]=spill[9]=X64_INDEX_ADDRESS;AirAllocation a={.last=last,.spill=spill};
  X64AddrPlan plans[]={{.at=5,.base=0,.index=1,.scale=3},{.at=6,.base=0,.index=1,.scale=3}};
  X64Layout L={.addr_plans=plans,.n_addr_plans=2};
  unsigned count[12]={0},units[12]={0},ends[12]={0},map[12]={1,2,0,0,0,0,0,0,1,0,0,3},which[32]={0},
    region_start[32]={0},uses[32]={0},edges[12]={0},pb[12]={0},var[]={1},freq[]={1024};
  uint8_t skip[12]={1,0,0,0,0,0,0,0,1},er[12]={0};
  X64RaObj obj[32]={0};obj[1]=(X64RaObj){.kind=1,.color=-1};
  X64Ra p={.read_count=count,.read_units=units,.read_end=ends,.map=map,.which=which,
    .start=region_start,.uses=uses,.edge_of=edges,.edge_read=er,.pb=pb,.var=var,.freq_at=freq,
    .shape_cap=32,.bank={.obj=obj,.n=3,.budget=5000},.bind={.skip=skip}};
  assert(x64ra_record_reads(&p,&f,&a,&L));
  assert(count[0]==2&&units[0]==4&&ends[0]==7&&count[8]==2&&units[8]==4&&ends[8]==12);
  assert(count[1]==5&&count[3]==0&&count[4]==0&&count[9]==0);
  assert(obj[1].benefit==8*1024);
  unsigned budget=50;
  assert(x64ra_read_leaf(&p,&f,&a,&L,X64_ADDR_NONE,11,1,0,0,0,&budget));
  assert(!x64ra_read_leaf(&p,&f,&a,&L,123456,11,1,0,0,0,&budget));
  /* Live unbound LOAD and dead unbound ARG are not rematerialization proofs. */
  assert(!x64ra_read_leaf(&p,&f,&a,&L,5,11,1,0,0,0,&budget));
  unsigned keep=map[1];map[1]=0;last[1]=0;
  assert(!x64ra_read_leaf(&p,&f,&a,&L,1,11,1,0,0,0,&budget));
  map[1]=keep;last[1]=12;
  assert(x64ra_region_children(&p,&f,&a,&L));
  assert(p.regions==2&&map[0]!=map[8]&&obj[map[0]].parent==1&&obj[map[8]].parent==1);
  assert(!skip[0]&&!skip[8]&&obj[map[0]].color>=0&&obj[map[8]].color>=0);
  free(p.operand);free(p.bank.seg);
}
/* Positive and deliberately invalid final entry contracts on the same
 * registers. The verifier gets no region-construction forest. */
static void typed_edges_and_island_contracts(void){
  AirValue v[]={V(VGET,0,0,0),V(NOP,0,0,0),V(VGET,0,0,0),V(NOP,0,0,0),V(NOP,0,0,0)};
  AirBlock bb[]={{.end=2,.exit=AIR_JMP,.target=1},{.start=2,.end=4,.exit=AIR_RET},{.start=4,.end=5,.exit=AIR_RET}};
  AirFunction f={.v=v,.nv=5,.block=bb,.nb=3,.nvars=1};
  unsigned map[]={2,0,2,0,0},var[]={1},at[]={0,0,1,1,2};
  unsigned read[]={1,0,1,0,0},end[]={2,0,4,0,0},roff[]={0,0,1,1},from[]={0,2};
  unsigned which[]={0,0,1},def[]={0,0,1},ph[]={0,0};uint8_t skip[]={0,0,1,0,0},only[]={0,0};
  AirAllocation a={.last=end};X64RaObj obj[3]={0};obj[2]=(X64RaObj){.kind=6,.color=1,.parent=1};
  AirCross x={.max_id=1};X64Ra p={.x=&x,.islands=1,.bank={.n=2,.obj=obj},.pb=at,.map=map,.var=var,
    .roff=roff,.from=from,.which=which,.def=def,.only_region=only,.phi_region=ph,.bind={.skip=skip},
    .read_end=end,.read_count=read};
  assert(x64ra_seg(&p.bank,2,x64ra_at(0,0),x64ra_endpos(&f,0)));
  assert(x64ra_seg(&p.bank,2,x64ra_at(1,2),x64ra_at(1,3)+3));
  assert(x64ra_verify_islands(&p,&f,&a));roff[2]=roff[3]=2;assert(!x64ra_verify_islands(&p,&f,&a));
  roff[2]=roff[3]=1;skip[0]=1;assert(!x64ra_verify_islands(&p,&f,&a));skip[0]=0;
  ++end[2];assert(!x64ra_verify_islands(&p,&f,&a));--end[2];
  /* All local incoming checks pass, but this disconnected closed cycle
   * never saw the establishing VGET. */
  bb[2].exit=AIR_JMP;bb[2].target=2;roff[3]=2;
  assert(x64ra_seg(&p.bank,2,x64ra_at(2,4),x64ra_endpos(&f,2)));
  assert(!x64ra_verify_islands(&p,&f,&a));free(p.bank.seg);
  v[0]=(AirValue){.op=AIR_IMM,.type=AIR_I64,.aux=2,.imm=UINT64_C(0xffffffffffff8000)};
  X64RaPlace q;map[0]=0;
  assert(x64ra_value_place(&p,&f,0,&q)&&q.kind==X64_RA_CONST&&q.id==v[0].imm);
  v[0].aux=4;v[0].imm=UINT64_MAX;assert(x64ra_value_place(&p,&f,0,&q)&&q.id==UINT64_MAX);
  v[0].symbol_kind=AIR_SYMBOL_WASM_TABLE;assert(!x64ra_value_place(&p,&f,0,&q));
}
/* A spilled phi with two physical inputs and no uncovered read needs no
 * canonical store. Check both edge programs against concrete input words;
 * no register/slot is preselected for the child. */
static void fully_covered_phi(void){
  AirValue v[]={V(IMM,0,0,1),V(IMM,0,0,7),V(VSET,1,0,0),V(IMM,0,0,9),V(VSET,3,0,0),
    V(VGET,0,0,0),V(VGET,0,0,0),V(ADD,5,6,0)};
  AirBlock bb[]={{.end=1,.exit=AIR_JNZ,.target=2},{.start=1,.end=3,.exit=AIR_JMP,.target=3},
    {.start=3,.end=5,.exit=AIR_JMP,.target=3},{.start=5,.end=8,.exit=AIR_RET,.result=7}};
  AirFunction f={.v=v,.nv=8,.block=bb,.nb=4,.nvars=1};
  unsigned block[]={0,1,2,3},off[]={0,2,3,4,4},to[]={1,2,3,3},head[]={0,0,0,1};
  unsigned roff[]={0,0,1,2,4},from[]={0,0,1,2},var[]={9},map[]={0,0,0,0,0,9,9,0};
  unsigned end[]={0,0,0,0,0,8,8,0},count[]={0,0,0,0,0,1,1,0},units[]={0,0,0,0,0,2,1,0};
  unsigned pb[]={0,1,1,2,2,3,3,3},edgeof[]={0,1,1,2,2,0,0,0},freq[]={1024,512,512,1024};
  unsigned which[24]={0},def[24]={[9]=4},uses[24]={0},ix[4]={0},length[4]={0},last[]={2,3,3,5,5,8,8,9};
  uint8_t skip[]={0,0,1,0,1,1,1,0},er[8]={0},demand[10]={[9]=1};
  X64RaEdge edges[]={{2,0,1,3,1,3},{3,1,2,3,3,5}};
  AirCrossInput in[]={{.pred=1,.edge=2,.value=2},{.pred=2,.edge=3,.value=4}};
  AirCrossValue vals[10]={[2]={.block=1,.root=2},[4]={.block=2,.root=4},[9]={.block=3,.root=9,.phi=1,.home=1}};
  AirCrossPhi phis[2]={[1]={.id=9,.block=3,.count=2}};AirCrossRequest req={0};
  AirCross x={.f=&f,.request=&req,.head=head,.input=in,.ni=2,.value=vals,.phi=phis,.np=1,.max_id=9,
    .graph={.n=4,.off=off,.to=to}};
  AirCrossLower l={.block_map=block,.nlocations=1};X64RaObj obj[24]={0};
  obj[9]=(X64RaObj){.color=-1,.slot=-1,.benefit=3072};AirAllocation a={.last=last};
  X64Layout L={.tmp0=0,.tmp1=10,.tmp2=11};
  X64Ra p={.x=&x,.l=&l,.bank={.n=9,.obj=obj,.budget=50000},.edge=edges,.ne=2,.edge_of=edgeof,
    .edge_read=er,.read_count=count,.read_end=end,.read_units=units,.pb=pb,.roff=roff,.from=from,.var=var,
    .map=map,.freq_at=freq,.def=def,.which=which,.uses=uses,.shape_cap=24,.selected_demand=demand,
    .bind={.skip=skip,.index=ix,.length=length}};
  assert(x64ra_seg(&p.bank,9,x64ra_at(3,5),x64ra_endpos(&f,3)));
  assert(x64ra_islands(&p,&f,&a,&L)&&p.islands==1&&p.primed==1&&p.eclipsed==1&&p.only_region[9]);
  assert(x64ra_verify_islands(&p,&f,&a));
  /* Missing edge, an original PRE operand without a corresponding adapter
   * read, and a live VGET absent from the selector ledger: none may silently
   * read a canonical stack value the emitter no longer establishes. */
  --p.ne;assert(!x64ra_verify_islands(&p,&f,&a));++p.ne;
  in[0].lhs=2;in[0].rhs=9;assert(!x64ra_verify_islands(&p,&f,&a));in[0].lhs=in[0].rhs=0;
  unsigned mapped=map[6];count[6]=0;map[6]=0;assert(!x64ra_verify_islands(&p,&f,&a));map[6]=mapped;count[6]=1;
  assert(x64ra_verify_islands(&p,&f,&a)&&x64ra_resolve(&p,&f,&L));
  unsigned c=map[5];assert(c==map[6]&&obj[c].kind==6&&obj[c].color>=0&&p.bind.used==2);
  for(unsigned b=1;b<=2;b++){
    X64RaCopy m=p.bind.steps[ix[b]-1];assert(length[b]==1&&m.src.kind==X64_RA_CONST&&
      m.src.id==(b==1?7u:9u)&&m.dst.kind==X64_RA_GPR&&m.dst.id==(unsigned)obj[c].color);
  }
  free(p.bank.seg);free(p.bank.link);free(p.bank.prices);free(p.only_region);free(p.phi_region);
  free(p.entry_head);free(p.entry_mark);free(p.entry_next);free(p.bind.steps);
}
/* Regression: x64_plan_addresses folds AIR_ADD(AIR_FRAME_ADDR(-16), 1) into an
 * X64AddrPlan and zeroes a->last[frame_addr]. x64_frame_weights_cached must NOT
 * promote slot -16 into a GPR while the sub-byte load still reads -15(%rbp).
 * Also verifies AIR_BITOP admission under native scalar SSA residency. */
static void residency_folded_frame_subbyte(void) {
  uint8_t pf64[2] = {0, 0};
  AirVar vars[2] = {{.type = AIR_U64}, {.type = AIR_U64}};
  AirValue v[24] = {
    /* B0: store arg0 to frame[-16], save arg1 to var0, branch on arg1 */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-16},
    {.op = AIR_STORE, .type = AIR_U64, .a = 2, .b = 0, .aux = 8},
    {.op = AIR_VSET, .type = AIR_U64, .a = 1, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
    {.op = AIR_VSET, .type = AIR_U64, .a = 5, .imm = 1},
    /* B1: load byte at frame[-16]+1 (via AIR_ADD), read full frame[-16], bitop */
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-16},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
    {.op = AIR_ADD, .type = AIR_U64, .a = 7, .b = 8},
    {.op = AIR_LOAD, .type = AIR_U64, .a = 9, .aux = 1},
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-16},
    {.op = AIR_LOAD, .type = AIR_U64, .a = 11, .aux = 8},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 3},
    {.op = AIR_BITOP, .type = AIR_U64, .a = 13, .b = 14, .aux = 2}, /* Bts(ptr, 3) */
    {.op = AIR_ADD, .type = AIR_U64, .a = 10, .b = 15},
    {.op = AIR_XOR, .type = AIR_U64, .a = 16, .b = 12},
    {.op = AIR_VSET, .type = AIR_U64, .a = 17, .imm = 1},
    /* B2: return var1 */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
  };
  AirBlock b[3] = {
    {.start = 0, .end = 7, .exit = AIR_NEXT},
    {.start = 7, .end = 19, .exit = AIR_NEXT},
    {.start = 19, .end = 20, .exit = AIR_RET, .result = 19},
  };
  AirCrossSource srcs[2] = {
    {.cir = 1, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
    {.cir = 2, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
  };
  AirCrossRequest req = {
    .source = srcs, .count = 2, .allocate = 1,
    .native_scalar_residency = 1, .use_loop_invariants = 1,
  };
  AirFunction f = {
    .v = v, .nv = 20, .vcap = 20, .block = b, .nb = 3, .bcap = 3,
    .vars = vars, .nvars = 2, .argc = 2, .param_f64 = pf64,
    .frame_size = 32, .is_aot = 1,
  };
  AirMachineCode mc = {0};
  AirCompileError err = {0};
  assert(air_compile_cross(&f, &mc, NULL, &err, &req));
  assert(req.allocated && mc.size > 0);
  size_t sz = (mc.size + 4095u) & ~(size_t)4095u;
  void *mem = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  memcpy(mem, mc.bytes, mc.size);
  assert(mprotect(mem, sz, PROT_READ | PROT_EXEC) == 0);
  typedef uint64_t (*Fn)(uint64_t, uint64_t *);
  Fn fn = (Fn)mem;
  uint64_t word = 0;
  uint64_t val = UINT64_C(0x112233445566AB88);
  uint64_t got = fn(val, &word);
  assert(word == 8u); /* bit 3 set by AIR_BITOP */
  assert(got == ((0xABu + 0u) ^ val));
  /* Second call: bit 3 was already set -> Bts returns 1 */
  got = fn(val, &word);
  assert(got == ((0xABu + 1u) ^ val));
  munmap(mem, sz);
  air_machine_code_dispose(&mc);
}

typedef struct {
  size_t off[128];
  unsigned loc[128];
  unsigned n;
} DbgLog;
static void test_dbg_cb(void *ctx, size_t off, unsigned loc) {
  DbgLog *d = (DbgLog *)ctx;
  if (off == SIZE_MAX) { d->n = 0; return; }
  if (d->n < 128) { d->off[d->n] = off; d->loc[d->n] = loc; d->n++; }
}
typedef struct {
  size_t off[128];
  int reg[128], disp[128];
  unsigned n;
} CfiLog;
static void test_cfi_cb(void *ctx, size_t off, int reg, int disp) {
  CfiLog *c = (CfiLog *)ctx;
  if (off == SIZE_MAX) { c->n = 0; return; }
  if (c->n < 128) { c->off[c->n] = off; c->reg[c->n] = reg; c->disp[c->n] = disp; c->n++; }
}
static uint64_t residency_loop_ref(uint64_t n, uint64_t seed) {
  uint64_t acc = seed, i = 0;
  while (i < n) {
    uint64_t step = (i & 1u) ? (acc ^ (i * 3u + 5u)) : (acc + i + 7u);
    acc = (acc >> 1) ^ step;
    i++;
  }
  return acc;
}
/* Verify lifted x64ra debug, CFI, PGO, and nb <= 64 gates:
 * 1. Exact machine-code byte parity with x64_debug / x64_cfi attached.
 * 2. Remapped debug PCs and CFI offsets stay strictly in-bounds after branch shortening.
 * 3. PGO block_counts + branch_prob compile & execute identically under x64ra. */
static void residency_debug_cfi_pgo_parity(void) {
  uint8_t pf64[2] = {0, 0};
  const AirVar vars0[3] = {{.type = AIR_U64}, {.type = AIR_U64}, {.type = AIR_U64}};
  const AirValue v0[28] = {
    /* B0: n -> var0, seed -> var1 (acc), 0 -> var2 (i) */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0, .line = 10, .debug_location = 1},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1, .line = 10, .debug_location = 1},
    {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0, .line = 10, .debug_location = 1},
    {.op = AIR_VSET, .type = AIR_U64, .a = 1, .imm = 1, .line = 11, .debug_location = 2},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 0, .line = 11, .debug_location = 2},
    {.op = AIR_VSET, .type = AIR_U64, .a = 4, .imm = 2, .line = 11, .debug_location = 2},
    /* B1 (loop header): if (!(i < n)) goto B4 */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2, .line = 12, .debug_location = 3},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0, .line = 12, .debug_location = 3},
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 6, .b = 7, .aux = AIR_CC_UGE, .line = 12, .debug_location = 3},
    /* B2 (body): if (i & 1) goto B3 else even */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2, .line = 13, .debug_location = 4},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1, .line = 13, .debug_location = 4},
    {.op = AIR_AND, .type = AIR_U64, .a = 9, .b = 10, .line = 13, .debug_location = 4},
    /* B3 (even): step = acc + i + 7 */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1, .line = 14, .debug_location = 5},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2, .line = 14, .debug_location = 5},
    {.op = AIR_ADD, .type = AIR_U64, .a = 12, .b = 13, .line = 14, .debug_location = 5},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 7, .line = 14, .debug_location = 5},
    {.op = AIR_ADD, .type = AIR_U64, .a = 14, .b = 15, .line = 14, .debug_location = 5},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1, .line = 15, .debug_location = 6},
    {.op = AIR_SHR, .type = AIR_U64, .a = 12, .b = 17, .line = 15, .debug_location = 6},
    {.op = AIR_XOR, .type = AIR_U64, .a = 18, .b = 16, .line = 15, .debug_location = 6},
    {.op = AIR_VSET, .type = AIR_U64, .a = 19, .imm = 1, .line = 15, .debug_location = 6},
    {.op = AIR_ADD, .type = AIR_U64, .a = 13, .b = 17, .line = 16, .debug_location = 7},
    {.op = AIR_VSET, .type = AIR_U64, .a = 21, .imm = 2, .line = 16, .debug_location = 7},
    /* B4 (odd): step = acc ^ (i*3 + 5), acc = (acc >> 1) ^ step, i++ */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1, .line = 17, .debug_location = 8},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2, .line = 17, .debug_location = 8},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 3, .line = 17, .debug_location = 8},
    {.op = AIR_MUL, .type = AIR_U64, .a = 24, .b = 25, .line = 17, .debug_location = 8},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 5, .line = 17, .debug_location = 8},
  };
  AirValue v[36];
  memcpy(v, v0, sizeof v0);
  v[28] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = 26, .b = 27, .line = 17, .debug_location = 8};
  v[29] = (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = 23, .b = 28, .line = 17, .debug_location = 8};
  v[30] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1, .line = 18, .debug_location = 9};
  v[31] = (AirValue){.op = AIR_SHR, .type = AIR_U64, .a = 23, .b = 30, .line = 18, .debug_location = 9};
  v[32] = (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = 31, .b = 29, .line = 18, .debug_location = 9};
  v[33] = (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = 32, .imm = 1, .line = 18, .debug_location = 9};
  v[34] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = 24, .b = 30, .line = 19, .debug_location = 10};
  v[35] = (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = 34, .imm = 2, .line = 19, .debug_location = 10};
  AirValue v_all[37];
  memcpy(v_all, v, sizeof v);
  /* B5 (exit): return var1 */
  v_all[36] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 1, .line = 20, .debug_location = 11};
  const AirBlock b0[6] = {
    {.start = 0, .end = 6, .exit = AIR_NEXT, .line = 10},
    {.start = 6, .end = 9, .exit = AIR_JNZ, .result = 8, .target = 5, .line = 12},
    {.start = 9, .end = 12, .exit = AIR_JNZ, .result = 11, .target = 4, .line = 13},
    {.start = 12, .end = 23, .exit = AIR_JMP, .target = 1, .line = 14},
    {.start = 23, .end = 36, .exit = AIR_JMP, .target = 1, .line = 17},
    {.start = 36, .end = 37, .exit = AIR_RET, .result = 36, .line = 20},
  };
  const uint32_t counts[6] = {10, 210, 200, 100, 100, 10};
  const uint16_t probs[6] = {32768, 3120, 32768, 32768, 32768, 32768};
  AirCrossSource srcs[3] = {
    {.cir = 1, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
    {.cir = 2, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
    {.cir = 3, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
  };

  AirMachineCode mc[4] = {{0}};
  DbgLog dbg_only = {0}, dbg_all = {0};
  CfiLog cfi_only = {0}, cfi_all = {0};
  for (int mode = 0; mode < 4; mode++) {
    AirValue vw[37]; AirBlock bw[6]; AirVar varsw[3];
    memcpy(vw, v_all, sizeof v_all);
    memcpy(bw, b0, sizeof b0);
    memcpy(varsw, vars0, sizeof vars0);
    AirCrossRequest req = {
      .source = srcs, .count = 3, .allocate = 1, .native_scalar_residency = 1,
    };
    AirFunction f = {
      .v = vw, .nv = 37, .vcap = 37, .block = bw, .nb = 6, .bcap = 6,
      .vars = varsw, .nvars = 3, .argc = 2, .param_f64 = pf64, .frame_size = 16, .is_aot = 1,
    };
    if (mode == 1) { f.x64_debug = test_dbg_cb; f.x64_debug_context = &dbg_only; }
    if (mode == 2) { f.x64_cfi = test_cfi_cb; f.x64_cfi_context = &cfi_only; }
    if (mode == 3) {
      f.x64_debug = test_dbg_cb; f.x64_debug_context = &dbg_all;
      f.x64_cfi = test_cfi_cb; f.x64_cfi_context = &cfi_all;
      f.block_counts = counts; f.branch_prob = probs;
    }
    AirCompileError err = {0};
    assert(air_compile_cross(&f, &mc[mode], NULL, &err, &req));
    assert(req.applied && req.allocated && mc[mode].size > 0);
  }
  /* Exact machine-code byte parity for debug and CFI under x64ra. */
  assert(mc[1].size == mc[0].size && memcmp(mc[1].bytes, mc[0].bytes, mc[0].size) == 0);
  assert(mc[2].size == mc[0].size && memcmp(mc[2].bytes, mc[0].bytes, mc[0].size) == 0);
  assert(dbg_only.n >= 5 && dbg_all.n >= 5);
  for (unsigned i = 0; i < dbg_only.n; i++) {
    assert(dbg_only.off[i] < mc[1].size && dbg_only.loc[i] > 0);
    if (i) assert(dbg_only.off[i] >= dbg_only.off[i - 1]);
  }
  assert(cfi_only.n > 0 && cfi_all.n > 0);
  for (unsigned i = 0; i < cfi_only.n; i++) assert(cfi_only.off[i] <= mc[2].size);
  for (unsigned i = 0; i < dbg_all.n; i++) assert(dbg_all.off[i] < mc[3].size && dbg_all.loc[i] > 0);
  for (unsigned i = 0; i < cfi_all.n; i++) assert(cfi_all.off[i] <= mc[3].size);

  /* Execute baseline and PGO+debug+CFI machine code against reference. */
  for (int m = 0; m < 4; m += 3) {
    size_t sz = (mc[m].size + 4095u) & ~(size_t)4095u;
    void *mem = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(mem != MAP_FAILED);
    memcpy(mem, mc[m].bytes, mc[m].size);
    assert(mprotect(mem, sz, PROT_READ | PROT_EXEC) == 0);
    typedef uint64_t (*LoopFn)(uint64_t, uint64_t);
    LoopFn fn = (LoopFn)mem;
    for (uint64_t n = 0; n <= 32; n++)
      assert(fn(n, UINT64_C(0x123456789abcdef0) + n * 17u) ==
             residency_loop_ref(n, UINT64_C(0x123456789abcdef0) + n * 17u));
    munmap(mem, sz);
  }
  for (int m = 0; m < 4; m++) air_machine_code_dispose(&mc[m]);
}

extern __attribute__((ms_abi)) double s4_win64_helper(double x, uint64_t k);
__asm__(".text\n"
        ".type s4_win64_helper,@function\n"
        "s4_win64_helper:\n"
        /* Verify Win64 16B stack alignment before call (rsp % 16 == 8 on entry). */
        "movq %rsp, %rax\n"
        "andl $15, %eax\n"
        "cmpl $8, %eax\n"
        "jne 1f\n"
        /* Clobber Win64 32B shadow space [rsp+8..rsp+39] and volatile xmm1..5. */
        "movq %rcx, 8(%rsp)\n"
        "movq %rdx, 16(%rsp)\n"
        "movq %r8,  24(%rsp)\n"
        "movq %r9,  32(%rsp)\n"
        "pxor %xmm1, %xmm1\n"
        "pxor %xmm2, %xmm2\n"
        "pxor %xmm3, %xmm3\n"
        "pxor %xmm4, %xmm4\n"
        "pxor %xmm5, %xmm5\n"
        /* Return xmm0 + (double)(rdx & 15) * 0.5 */
        "andl $15, %edx\n"
        "cvtsi2sdq %rdx, %xmm1\n"
        "addsd %xmm1, %xmm0\n"
        "addsd %xmm0, %xmm0\n"
        "ret\n"
        "1: ud2\n"
        ".size s4_win64_helper,.-s4_win64_helper\n");

static __attribute__((noinline)) uint64_t s4_sysv_helper(uint64_t x, uint64_t y) {
  return (x * 3u + y) ^ 0x55u;
}

static void *s4_map_exec(const AirMachineCode *mc, size_t *sz_out) {
  size_t sz = (mc->size + 4095u) & ~(size_t)4095u;
  void *mem = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  memcpy(mem, mc->bytes, mc->size);
  assert(mprotect(mem, sz, PROT_READ | PROT_EXEC) == 0);
  *sz_out = sz;
  return mem;
}

static void residency_s4_abi_asm_win64(void) {
  /* 1. Win64 x64ra: 10 live F64 cross-block vars (forcing xmm6..15 saves)
   *    plus a Win64 ms_abi call inside the loop writing its 32B shadow space. */
  {
    enum { NF = 10 };
    AirVar vars[NF + 2];
    AirCrossSource srcs[NF + 2];
    for (unsigned j = 0; j < NF; j++) {
      vars[j] = (AirVar){.type = AIR_F64};
      srcs[j] = (AirCrossSource){.cir = j + 1u, .type = AIR_F64, .local = 1, .bits = 64};
    }
    vars[NF] = (AirVar){.type = AIR_U64};     /* n */
    vars[NF + 1] = (AirVar){.type = AIR_U64}; /* i */
    srcs[NF] = (AirCrossSource){.cir = NF + 1u, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1};
    srcs[NF + 1] = (AirCrossSource){.cir = NF + 2u, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1};

    AirValue v[128];
    unsigned nv = 0;
    /* B0: entry args (n, base_f64, helper_ptr) */
    unsigned b0_start = nv;
    unsigned a_n = nv; v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0};
    unsigned a_x = nv; v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_F64, .imm = 1};
    unsigned a_fn = nv; v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 2};
    v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = a_n, .imm = NF};
    unsigned z0 = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0};
    v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = z0, .imm = NF + 1u};
    for (unsigned j = 0; j < NF; j++) {
      double off = (double)(j + 1u);
      uint64_t bits;
      memcpy(&bits, &off, 8);
      unsigned c = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_F64, .imm = bits};
      unsigned s = nv; v[nv++] = (AirValue){.op = AIR_FADD, .type = AIR_F64, .a = a_x, .b = c};
      v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_F64, .a = s, .imm = j};
    }
    unsigned b0_end = nv;

    /* B1: header if (i >= n) goto B3 */
    unsigned b1_start = nv;
    unsigned gi = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = NF + 1u};
    unsigned gn = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = NF};
    unsigned cmp = nv; v[nv++] = (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = gi, .b = gn, .aux = AIR_CC_UGE};
    unsigned b1_end = nv;

    /* B2: body calls helper(var0, i) and rotates/updates all 10 F64 vars */
    unsigned b2_start = nv;
    unsigned bi = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = NF + 1u};
    unsigned fv[NF];
    for (unsigned j = 0; j < NF; j++) {
      fv[j] = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_F64, .imm = j};
    }
    unsigned fn_imm = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = (uintptr_t)s4_win64_helper};
    unsigned call_res = nv; v[nv++] = (AirValue){.op = AIR_CALL, .type = AIR_F64, .a = fn_imm, .aux = 0};
    for (unsigned j = 0; j < NF; j++) {
      unsigned upd = nv; v[nv++] = (AirValue){.op = AIR_FADD, .type = AIR_F64, .a = fv[j], .b = call_res};
      v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_F64, .a = upd, .imm = j};
    }
    unsigned one = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1};
    unsigned inc = nv; v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = bi, .b = one};
    v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = inc, .imm = NF + 1u};
    unsigned b2_end = nv;

    /* B3: sum all 10 F64 vars and return */
    unsigned b3_start = nv;
    unsigned sum = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_F64, .imm = 0};
    for (unsigned j = 1; j < NF; j++) {
      unsigned g = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_F64, .imm = j};
      unsigned s = nv; v[nv++] = (AirValue){.op = AIR_FADD, .type = AIR_F64, .a = sum, .b = g};
      sum = s;
    }
    unsigned b3_end = nv;
    (void)a_fn;

    AirBlock blk[4] = {
      {.start = b0_start, .end = b0_end, .exit = AIR_NEXT},
      {.start = b1_start, .end = b1_end, .exit = AIR_JNZ, .result = cmp, .target = 3},
      {.start = b2_start, .end = b2_end, .exit = AIR_JMP, .target = 1},
      {.start = b3_start, .end = b3_end, .exit = AIR_RET, .result = sum},
    };
    AirCallArg cargs[2] = {{.val = fv[0], .is_f64 = 1}, {.val = bi, .is_f64 = 0}};
    AirCall calls[1] = {{.arg_start = 0, .nargs = 2, .ret_f64 = 1}};
    uint8_t pf64[3] = {0, 1, 0};
    AirFunction f = {
      .v = v, .nv = nv, .vcap = 128, .block = blk, .nb = 4, .bcap = 4,
      .vars = vars, .nvars = NF + 2u, .argc = 3, .param_f64 = pf64, .ret_f64 = 1,
      .calls = calls, .ncalls = 1, .call_args = cargs, .ncall_args = 2, .is_aot = 1,
    };
    AirCrossRequest req = {.source = srcs, .count = NF + 2u, .allocate = 1, .native_scalar_residency = 1};
    AirMachineCode mc = {0};
    AirCompileError err = {0};
    assert(air_compile_cross_target(AIR_TARGET_X64_WIN64, &f, &mc, NULL, &err, &req));
    assert(req.applied && req.allocated && req.residents >= 8);

    size_t sz;
    void *mem = s4_map_exec(&mc, &sz);
    double (__attribute__((ms_abi)) *volatile fn)(uint64_t, double, uint64_t) = mem;
    for (uint64_t n = 0; n <= 6; n++) {
      double acc[NF];
      for (unsigned j = 0; j < NF; j++) acc[j] = 1.25 + (double)(j + 1u);
      for (uint64_t i = 0; i < n; i++) {
        double r = (acc[0] + (double)(i & 15u)) * 2.0;
        for (unsigned j = 0; j < NF; j++) acc[j] += r;
      }
      double ref = 0.0;
      for (unsigned j = 0; j < NF; j++) ref += acc[j];
      double got = fn(n, 1.25, 0);
      assert(got == ref);
    }
    munmap(mem, sz);
    air_machine_code_dispose(&mc);
  }

  /* 2. Opaque AIR_RAW_ASM (explicit clobber contract) + npins (AIR_PIN_GET/SET). */
  {
    static const uint8_t nop_byte[1] = {0x90};
    AirRawAsm asms[1] = {{
      .bytes = nop_byte, .len = 1, .contract = 1,
      .gpr_clobbers = (1u << 3) | (1u << 12), /* rbx, r12 */
    }};
    AirVar vars[2] = {{.type = AIR_U64}, {.type = AIR_U64}};
    AirCrossSource srcs[2] = {
      {.cir = 1, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
      {.cir = 2, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
    };
    AirValue v[] = {
      /* B0 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 7},
      {.op = AIR_PIN_SET, .type = AIR_U64, .a = 2, .aux = 15},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 4, .imm = 1},
      /* B1: header if (n == 0) goto B3 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      {.op = AIR_ICMP, .type = AIR_BOOL, .a = 6, .b = 7, .aux = AIR_CC_EQ},
      /* B2: body with raw asm + pin get/set */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
      {.op = AIR_RAW_ASM, .type = AIR_U64, .aux = 0},
      {.op = AIR_PIN_GET, .type = AIR_U64, .aux = 15},
      {.op = AIR_ADD, .type = AIR_U64, .a = 10, .b = 12},
      {.op = AIR_VSET, .type = AIR_U64, .a = 13, .imm = 1},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
      {.op = AIR_ADD, .type = AIR_U64, .a = 12, .b = 15},
      {.op = AIR_PIN_SET, .type = AIR_U64, .a = 16, .aux = 15},
      {.op = AIR_SUB, .type = AIR_U64, .a = 9, .b = 15},
      {.op = AIR_VSET, .type = AIR_U64, .a = 18, .imm = 0},
      /* B3: exit */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    };
    AirBlock blk[4] = {
      {.start = 0, .end = 6, .exit = AIR_NEXT},
      {.start = 6, .end = 9, .exit = AIR_JNZ, .result = 8, .target = 3},
      {.start = 9, .end = 20, .exit = AIR_JMP, .target = 1},
      {.start = 20, .end = 21, .exit = AIR_RET, .result = 20},
    };
    uint8_t pf64[1] = {0};
    AirFunction f = {
      .v = v, .nv = 21, .vcap = 21, .block = blk, .nb = 4, .bcap = 4,
      .vars = vars, .nvars = 2, .argc = 1, .param_f64 = pf64,
      .asms = asms, .nasms = 1, .npins = 1, .pin_regs = {15}, .is_aot = 1,
    };
    AirCrossRequest req = {.source = srcs, .count = 2, .allocate = 1, .native_scalar_residency = 1};
    AirMachineCode mc = {0};
    AirRelocs rel = {0};
    AirCompileError err = {0};
    assert(air_compile_cross(&f, &mc, &rel, &err, &req));
    assert(req.applied && req.allocated && req.residents >= 1);
    size_t sz;
    void *mem = s4_map_exec(&mc, &sz);
    uint64_t (*fn)(uint64_t) = mem;
    /* sum_{k=0..n-1} (7 + k) = 7*n + n*(n-1)/2 */
    for (uint64_t n = 0; n <= 10; n++)
      assert(fn(n) == 7u * n + n * (n ? n - 1u : 0u) / 2u);
    munmap(mem, sz);
    air_relocs_dispose(&rel);
    air_machine_code_dispose(&mc);
  }

  /* 3. is_vararg + AIR_SYSV_VA_START in multi-block x64ra function. */
  {
    AirVar vars[2] = {{.type = AIR_U64}, {.type = AIR_U64}};
    AirCrossSource srcs[2] = {
      {.cir = 1, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
      {.cir = 2, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
    };
    AirValue v[] = {
      /* B0: va_start(&frame[0]), read reg_save_area (offset 16 in va_list) */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
      {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = 0},
      {.op = AIR_SYSV_VA_START, .type = AIR_U64, .a = 2},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 16},
      {.op = AIR_ADD, .type = AIR_U64, .a = 2, .b = 4},
      {.op = AIR_LOAD, .type = AIR_U64, .a = 5, .aux = 8}, /* reg_save_area */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 8},          /* arg1 slot in reg_save_area */
      {.op = AIR_ADD, .type = AIR_U64, .a = 6, .b = 7},
      {.op = AIR_LOAD, .type = AIR_U64, .a = 8, .aux = 8}, /* first variadic arg */
      {.op = AIR_VSET, .type = AIR_U64, .a = 9, .imm = 1},
      /* B1: if (arg0 == 0) goto B3 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      {.op = AIR_ICMP, .type = AIR_BOOL, .a = 11, .b = 12, .aux = AIR_CC_EQ},
      /* B2: acc += arg0; arg0-- */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
      {.op = AIR_ADD, .type = AIR_U64, .a = 15, .b = 14},
      {.op = AIR_VSET, .type = AIR_U64, .a = 16, .imm = 1},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
      {.op = AIR_SUB, .type = AIR_U64, .a = 14, .b = 18},
      {.op = AIR_VSET, .type = AIR_U64, .a = 19, .imm = 0},
      /* B3: return acc */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    };
    AirBlock blk[4] = {
      {.start = 0, .end = 11, .exit = AIR_NEXT},
      {.start = 11, .end = 14, .exit = AIR_JNZ, .result = 13, .target = 3},
      {.start = 14, .end = 21, .exit = AIR_JMP, .target = 1},
      {.start = 21, .end = 22, .exit = AIR_RET, .result = 21},
    };
    uint8_t pf64[1] = {0};
    AirFunction f = {
      .v = v, .nv = 22, .vcap = 22, .block = blk, .nb = 4, .bcap = 4,
      .vars = vars, .nvars = 2, .argc = 1, .param_f64 = pf64,
      .frame_size = 24, .is_vararg = 1, .is_aot = 1,
    };
    AirCrossRequest req = {.source = srcs, .count = 2, .allocate = 1, .native_scalar_residency = 1};
    AirMachineCode mc = {0};
    AirCompileError err = {0};
    assert(air_compile_cross(&f, &mc, NULL, &err, &req));
    assert(req.applied && req.allocated);
    size_t sz;
    void *mem = s4_map_exec(&mc, &sz);
    uint64_t (*fn)(uint64_t, ...) = mem;
    assert(fn(5, UINT64_C(100)) == 100u + 15u);
    assert(fn(0, UINT64_C(42)) == 42u);
    munmap(mem, sz);
    air_machine_code_dispose(&mc);
  }

  /* 4. has_setjmp + call in multi-block x64ra function. */
  {
    AirVar vars[2] = {{.type = AIR_U64}, {.type = AIR_U64}};
    AirCrossSource srcs[2] = {
      {.cir = 1, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
      {.cir = 2, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
    };
    AirValue v[] = {
      /* B0 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 1, .imm = 1},
      /* B1: if (n == 0) goto B3 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      {.op = AIR_ICMP, .type = AIR_BOOL, .a = 4, .b = 5, .aux = AIR_CC_EQ},
      /* B2: acc = s4_sysv_helper(acc, n); n-- */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
      {.op = AIR_IMM, .type = AIR_U64, .imm = (uintptr_t)s4_sysv_helper},
      {.op = AIR_CALL, .type = AIR_U64, .a = 9, .aux = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 10, .imm = 1},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
      {.op = AIR_SUB, .type = AIR_U64, .a = 7, .b = 12},
      {.op = AIR_VSET, .type = AIR_U64, .a = 13, .imm = 0},
      /* B3 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    };
    AirBlock blk[4] = {
      {.start = 0, .end = 4, .exit = AIR_NEXT},
      {.start = 4, .end = 7, .exit = AIR_JNZ, .result = 6, .target = 3},
      {.start = 7, .end = 15, .exit = AIR_JMP, .target = 1},
      {.start = 15, .end = 16, .exit = AIR_RET, .result = 15},
    };
    AirCallArg cargs[2] = {{.val = 8}, {.val = 7}};
    AirCall calls[1] = {{.arg_start = 0, .nargs = 2}};
    uint8_t pf64[2] = {0, 0};
    AirFunction f = {
      .v = v, .nv = 16, .vcap = 16, .block = blk, .nb = 4, .bcap = 4,
      .vars = vars, .nvars = 2, .argc = 2, .param_f64 = pf64,
      .calls = calls, .ncalls = 1, .call_args = cargs, .ncall_args = 2,
      .has_setjmp = 1, .is_aot = 1,
    };
    AirCrossRequest req = {.source = srcs, .count = 2, .allocate = 1, .native_scalar_residency = 1};
    AirMachineCode mc = {0};
    AirCompileError err = {0};
    assert(air_compile_cross(&f, &mc, NULL, &err, &req));
    assert(req.applied && req.allocated);
    size_t sz;
    void *mem = s4_map_exec(&mc, &sz);
    uint64_t (*fn)(uint64_t, uint64_t) = mem;
    uint64_t acc = 9;
    for (uint64_t n = 4; n > 0; n--) acc = s4_sysv_helper(acc, n);
    assert(fn(4, 9) == acc);
    munmap(mem, sz);
    air_machine_code_dispose(&mc);
  }

  /* 5. x64_no_sse + AIR_STACK_SAVE/ALLOC/RESTORE + AIR_STRLEN + AIR_MEMCMP_SMALL
   *    + AIR_ATOMIC_RMW + AIR_ATOMIC_CAS in multi-block x64ra loop. */
  {
    AirVar vars[3] = {{.type = AIR_U64}, {.type = AIR_U64}, {.type = AIR_U64}};
    AirCrossSource srcs[3] = {
      {.cir = 1, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
      {.cir = 2, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
      {.cir = 3, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
    };
    AirValue v[] = {
      /* B0: arg0 = ptr, arg1 = n, arg2 = str */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
      {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 1, .imm = 1},
      {.op = AIR_STACK_SAVE, .type = AIR_U64},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 32},
      {.op = AIR_STACK_ALLOC, .type = AIR_U64, .a = 6, .aux = 16},
      {.op = AIR_LOAD, .type = AIR_U64, .a = 2, .aux = 8},
      {.op = AIR_STORE, .type = AIR_U64, .a = 7, .b = 8, .aux = 8},
      {.op = AIR_STRLEN, .type = AIR_U64, .a = 7},
      {.op = AIR_MEMCMP_SMALL, .type = AIR_U64, .a = 7, .b = 2, .imm = 8},
      {.op = AIR_ADD, .type = AIR_U64, .a = 10, .b = 11},
      {.op = AIR_STACK_RESTORE, .type = AIR_U64, .a = 5},
      {.op = AIR_VSET, .type = AIR_U64, .a = 12, .imm = 2},
      /* B1: if (n == 0) goto B3 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      {.op = AIR_ICMP, .type = AIR_BOOL, .a = 15, .b = 16, .aux = AIR_CC_EQ},
      /* B2: old = atomic_add(ptr, 3); cas(ptr, old+3, old+5); acc += old; n-- */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 2},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 3},
      {.op = AIR_ATOMIC_RMW, .type = AIR_U64, .a = 18, .b = 21, .aux = 8},
      {.op = AIR_ADD, .type = AIR_U64, .a = 22, .b = 21},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 5},
      {.op = AIR_ADD, .type = AIR_U64, .a = 22, .b = 24},
      {.op = AIR_ATOMIC_CAS, .type = AIR_U64, .a = 18, .b = 23, .c = 25, .aux = 8},
      {.op = AIR_ADD, .type = AIR_U64, .a = 20, .b = 26},
      {.op = AIR_VSET, .type = AIR_U64, .a = 27, .imm = 2},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
      {.op = AIR_SUB, .type = AIR_U64, .a = 19, .b = 29},
      {.op = AIR_VSET, .type = AIR_U64, .a = 30, .imm = 1},
      /* B3 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 2},
    };
    AirBlock blk[4] = {
      {.start = 0, .end = 15, .exit = AIR_NEXT},
      {.start = 15, .end = 18, .exit = AIR_JNZ, .result = 17, .target = 3},
      {.start = 18, .end = 32, .exit = AIR_JMP, .target = 1},
      {.start = 32, .end = 33, .exit = AIR_RET, .result = 32},
    };
    uint8_t pf64[3] = {0, 0, 0};
    AirFunction f = {
      .v = v, .nv = 33, .vcap = 33, .block = blk, .nb = 4, .bcap = 4,
      .vars = vars, .nvars = 3, .argc = 3, .param_f64 = pf64,
      .x64_no_sse = 1, .x64_no_x87 = 1, .is_aot = 1,
    };
    AirCrossRequest req = {.source = srcs, .count = 3, .allocate = 1, .native_scalar_residency = 1};
    AirMachineCode mc = {0};
    AirCompileError err = {0};
    assert(air_compile_cross(&f, &mc, NULL, &err, &req));
    assert(req.applied && req.allocated && req.residents >= 2);
    size_t sz;
    void *mem = s4_map_exec(&mc, &sz);
    uint64_t (*fn)(uint64_t *, uint64_t, const char *) = mem;
    uint64_t counter = 10;
    const char word[8] = "hello\0\0";
    uint64_t got = fn(&counter, 4, word);
    /* Initial acc = strlen("hello") + memcmp("hello", "hello", 8) = 5 + 0 = 5.
     * Iter 0: counter 10->13, cas(13->15) returns 13; acc=18
     * Iter 1: counter 15->18, cas(18->20) returns 18; acc=36
     * Iter 2: counter 20->23, cas(23->25) returns 23; acc=59
     * Iter 3: counter 25->28, cas(28->30) returns 28; acc=87 */
    assert(counter == 30u && got == 87u);
    munmap(mem, sz);
    air_machine_code_dispose(&mc);
  }

  /* 6. c_preserve_none multi-block x64ra verification. */
  {
    AirVar vars[2] = {{.type = AIR_U64}, {.type = AIR_U64}};
    AirCrossSource srcs[2] = {
      {.cir = 1, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
      {.cir = 2, .type = AIR_U64, .local = 1, .bits = 64, .is_unsigned = 1},
    };
    AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
      {.op = AIR_VSET, .type = AIR_U64, .a = 2, .imm = 1},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      {.op = AIR_ICMP, .type = AIR_BOOL, .a = 4, .b = 5, .aux = AIR_CC_EQ},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
      {.op = AIR_ADD, .type = AIR_U64, .a = 8, .b = 7},
      {.op = AIR_VSET, .type = AIR_U64, .a = 9, .imm = 1},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
      {.op = AIR_SUB, .type = AIR_U64, .a = 7, .b = 11},
      {.op = AIR_VSET, .type = AIR_U64, .a = 12, .imm = 0},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    };
    AirBlock blk[4] = {
      {.start = 0, .end = 4, .exit = AIR_NEXT},
      {.start = 4, .end = 7, .exit = AIR_JNZ, .result = 6, .target = 3},
      {.start = 7, .end = 14, .exit = AIR_JMP, .target = 1},
      {.start = 14, .end = 15, .exit = AIR_RET, .result = 14},
    };
    uint8_t pf64[1] = {0};
    AirFunction f = {
      .v = v, .nv = 15, .vcap = 15, .block = blk, .nb = 4, .bcap = 4,
      .vars = vars, .nvars = 2, .argc = 1, .param_f64 = pf64,
      .c_preserve_none = 1, .is_aot = 1,
    };
    AirCrossRequest req = {.source = srcs, .count = 2, .allocate = 1, .native_scalar_residency = 1};
    AirMachineCode mc = {0};
    AirCompileError err = {0};
    assert(air_compile_cross(&f, &mc, NULL, &err, &req));
    assert(req.applied && req.allocated && req.residents >= 1);
    air_machine_code_dispose(&mc);
  }
}

/* Compare the read-only trial tree to explicit interval intersection. Two
 * disjoint lifetimes belong to one owner, so its hole must stay available.
 * A move or removal must change what the next hypothetical query observes. */
static void readonly_recolor_overlap(void) {
  X64RaObj obj[6]={0};
  X64RaBank bank={.n=5,.obj=obj,.budget=100000000};
  const unsigned ids[]={1,2,1,3,4,5};
  const unsigned lo[]={1,6,12,16,30,45},hi[]={4,11,15,29,41,46};
  for(unsigned id=1;id<=5;id++)obj[id].color=obj[id].slot=-1;
  for(unsigned i=0;i<6;i++)assert(x64ra_seg(&bank,ids[i],lo[i],hi[i]));
  for(unsigned id=1;id<=5;id++)x64ra_color(&bank,id,1);
  for(unsigned phase=0;phase<3;phase++){
    if(phase==1)x64ra_color(&bank,1,-1);
    if(phase==2)x64ra_color(&bank,1,2);
    for(unsigned reg=1;reg<=2;reg++)for(unsigned id=1;id<=5;id++)
      for(unsigned a=0;a<47;a++)for(unsigned b=a+1;b<=48;b++){
        int hit=0,others=0;
        for(unsigned k=0;k<6;k++)if(obj[ids[k]].color==(int)reg && lo[k]<b && a<hi[k]){
          if(ids[k]==id)hit=1;else others=1;
        }
        assert(x64ra_clear_selected(&bank,bank.tree[0][reg],a,b,id,0)==!others);
        assert(x64ra_clear_selected(&bank,bank.tree[0][reg],a,b,id,1)==!hit);
      }
  }
  bank.budget=0;
  assert(!x64ra_clear_selected(&bank,bank.tree[0][2],1,2,1,1));
  free(bank.seg);
}

static void resource_shaped_ra(void) {
  /* Same values: sparse large blocks fit, but the dense live-name matrix
   * does not. Reject invalid representation sizes before multiplication. */
  assert(x64ra_fits_shape(65536,4096,4096,0));
  assert(x64ra_fits_shape(75000,6000,128,0));
  assert(!x64ra_fits_shape(75000,6000,8192,0));
  assert(x64ra_fits_shape(140000,9000,256,1));
  assert(!x64ra_fits_shape(~0u,~0u,~0u,1));
  assert(!x64ra_fits_shape(32,0,1,0));
  X64RaObj obj[2]={0};
  X64RaBank bank={.n=1,.obj=obj,.seg_limit=257};
  for(unsigned j=0;j<257;j++)assert(x64ra_seg(&bank,1,2*j,2*j+1));
  assert(bank.cap==258&&!x64ra_seg(&bank,1,999,1000)&&bank.ns==257);
  free(bank.seg);
}

/* Compare every visible result, including the precise unsigned budget:
 * near exhaustion the original loop may report a collision on a hole. */
static void packed_slot_oracle(void){
  X64RaSlotSeg seg[80];
  uint64_t groups[8];
  const unsigned lens[]={1,15,16,17,31,32,33};
  const unsigned budgets[]={0,1,2,15,16,17,31,32,33,35,4095,4096,UINT_MAX};
  uint32_t state=0x912eb3u;
  for(unsigned trial=0;trial<224;trial++){
    unsigned xn=lens[trial%7],yn=lens[(trial/7)%7],sh=trial%6;
    unsigned off=(trial&8)?UINT_MAX-2048u:0;
    X64RaSlotList x={0,xn,0},y={40,yn,4};
    uint64_t xspan=0,yspan=0;
    memset(groups,0,sizeof groups);
    for(unsigned lane=0;lane<2;lane++){
      X64RaSlotList list=lane?y:x;
      for(unsigned j=0;j<list.n;j++){
        state=state*1664525u+1013904223u;
        unsigned lo=off+(state%1536u),hi=lo+1u+((state>>16)%33u);
        /* Exact endpoint adjacency and sparse holes, shuffled list order. */
        if(trial%3==1){lo=off+2u*((state>>8)%500u)+lane;hi=lo+1u;}
        seg[list.at+j]=(X64RaSlotSeg){lo,hi};
        uint64_t bits=x64ra_seg_bits(lo,hi,sh);
        groups[list.block+j/X64RA_SLOT_BLOCK]|=bits;
        if(lane)yspan|=bits;else xspan|=bits;
      }
    }
    for(unsigned z=0;z<sizeof(budgets)/sizeof(*budgets);z++){
      unsigned initial=budgets[z],left=initial,actual=initial;int want=0;
      if(xspan&yspan)for(unsigned i=0;i<xn&&!want;i++)for(unsigned j=0;j<yn;j++){
        if(!--left || (seg[i].lo<seg[40+j].hi && seg[40+j].lo<seg[i].hi)){want=1;break;}
      }
      int got=(xspan&yspan)?x64ra_packed_overlap(seg,groups,sh,yspan,&x,&y,&actual):0;
      assert(got==want && actual==left);
    }
  }
}

static void optional_slot_index_oom(void){
  enum {N=80};
  X64Ra p={0};int expected[N];unsigned nslot=0;
  p.bank.n=N;p.bank.obj=calloc(N+1u,sizeof *p.bank.obj);assert(p.bank.obj);
  for(unsigned id=1;id<=N;id++){
    X64RaObj *o=p.bank.obj+id;o->color=-1;o->slot=-1;
    if(id%4u==0)o->vec_bytes=16;
    assert(x64ra_seg(&p.bank,id,4,11));
    assert(x64ra_seg(&p.bank,id,40u+id,41u+id));
  }
  assert(x64ra_assign_slots(&p,&nslot) && nslot>64);
  for(unsigned id=1;id<=N;id++)expected[id-1]=p.bank.obj[id].slot;
  for(unsigned pass=0;pass<2;pass++){
    unsigned n=0;
    for(unsigned id=1;id<=N;id++)p.bank.obj[id].slot=-1;
    if(pass==0)fail_slot_malloc=(N+2u*N/X64RA_SLOT_BLOCK)*sizeof(uint64_t)
                               +N*sizeof(X64RaSlotList)+2u*N*sizeof(X64RaSlotSeg);
    else fail_slot_grow=128u*sizeof(uint32_t);
    assert(x64ra_assign_slots(&p,&n)&&n==nslot);
    assert(!fail_slot_malloc&&!fail_slot_grow);
    for(unsigned id=1;id<=N;id++)assert(p.bank.obj[id].slot==expected[id-1]);
  }
  free(p.bank.obj);free(p.bank.seg);
}

int main(void) {
  optional_call_mover_plan();
  packed_slot_oracle();
  optional_slot_index_oom();
  readonly_recolor_overlap();
  resource_shaped_ra();
  residency_s4_abi_asm_win64();
  residency_debug_cfi_pgo_parity();
  residency_folded_frame_subbyte();
  selected_transfer_contract();fully_covered_phi();typed_edges_and_island_contracts();
  selected_interval_contract();selected_choice_contracts();cyclic_native_contract(0);cyclic_native_contract(1);cyclic_native_contract(2);placed_native_branches();selected_reload_ledger();
  var_regional_cold_call_split();
  for (unsigned w = 16; w <= 64; w *= 2) {
    if (w == 32 && !__builtin_cpu_supports("avx2")) continue;
    if (w == 64 && !__builtin_cpu_supports("avx512f")) continue;
    for (int call = 0; call <= 1; ++call) {
      portable_fold(w, AIR_U32, AIR_LANE_ADD, call);
      portable_fold(w, AIR_I64, AIR_LANE_ADD, call);
      portable_fold(w, AIR_I32, AIR_LANE_ADD, call);
      portable_fold(w, AIR_I32, AIR_LANE_XOR, call);
      portable_fold(w, AIR_U64, AIR_LANE_XOR, call);
      if (w < 64) {
        portable_fold(w, AIR_I16, AIR_LANE_XOR, call);
        portable_fold(w, AIR_I8, AIR_LANE_XOR, call);
      }
      vector_fold(w, AIR_U64, AIR_LANE_ADD, call);
      vector_fold(w, AIR_U32, AIR_LANE_ADD, call);
      vector_fold(w, AIR_U64, AIR_LANE_XOR, call);
      vector_fold(w, AIR_U32, AIR_LANE_XOR, call);
      if (w < 64) {
        vector_fold(w, AIR_U16, AIR_LANE_XOR, call);
        vector_fold(w, AIR_U8, AIR_LANE_XOR, call);
      }
    }
    vector_swaps(1, w, 0, 0);
    vector_swaps(5, w, 0, 0);
    vector_swaps(5, w, 1, 0);
    vector_swaps(1, w, 0, 1);
    vector_swaps(8, w, 0, 0);
  }
  vector_mem_guards();
  vector_fallback();
  reject_vector_homes();
  frame_result_footprints();
  return 0;
}
