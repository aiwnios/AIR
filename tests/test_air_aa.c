/* Unit tests for the shared frame-range alias query (include/air/air_aa.h). */
#undef NDEBUG
#include "air/air_aa.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>

static AirFrameRange known(int64_t offset, uint32_t width) {
  return (AirFrameRange){offset, width, 1};
}

static void test_overlap(void) {
  /* Adjacent ranges are disjoint: [0,8) and [8,8). */
  assert(!air_aa_ranges_overlap(known(0, 8), known(8, 8)));
  assert(!air_aa_ranges_overlap(known(8, 8), known(0, 8)));
  /* One-byte overlap. */
  assert(air_aa_ranges_overlap(known(0, 8), known(7, 8)));
  /* Nested and identical. */
  assert(air_aa_ranges_overlap(known(-16, 16), known(-8, 4)));
  assert(air_aa_ranges_overlap(known(-8, 8), known(-8, 8)));
  /* Disjoint on the negative side. */
  assert(!air_aa_ranges_overlap(known(-16, 8), known(-8, 8)));
  /* Overflow at the top of the address space is conservatively overlap. */
  assert(air_aa_ranges_overlap(known(INT64_MAX - 3, 8), known(0, 8)));
}

static void test_equal(void) {
  assert(air_aa_ranges_equal(known(-8, 8), known(-8, 8)));
  assert(!air_aa_ranges_equal(known(-8, 8), known(-8, 4)));
  assert(!air_aa_ranges_equal(known(-8, 8), known(0, 8)));
  /* Unknown locations are never equal, even to each other. */
  assert(!air_aa_ranges_equal(air_aa_unknown(), air_aa_unknown()));
  assert(!air_aa_ranges_equal(known(0, 8), air_aa_unknown()));
}

static void test_contains(void) {
  assert(air_aa_ranges_contains(known(0, 16), known(4, 8)));
  assert(air_aa_ranges_contains(known(-16, 16), known(-8, 8)));
  assert(air_aa_ranges_contains(known(0, 8), known(0, 8)));
  assert(!air_aa_ranges_contains(known(4, 8), known(0, 16)));
  /* Touching is not containment. */
  assert(!air_aa_ranges_contains(known(0, 8), known(8, 8)));
  assert(!air_aa_ranges_contains(known(-8, 8), known(-16, 8)));
  /* Empty inner range at the outer start is contained. */
  assert(air_aa_ranges_contains(known(0, 8), known(0, 0)));
}

static void test_may_alias(void) {
  /* Unknown locations alias everything. */
  assert(air_aa_may_alias(air_aa_unknown(), known(0, 8)));
  assert(air_aa_may_alias(known(0, 8), air_aa_unknown()));
  assert(air_aa_may_alias(air_aa_unknown(), air_aa_unknown()));
  /* Known ranges alias exactly when they overlap. */
  assert(!air_aa_may_alias(known(0, 8), known(8, 8)));
  assert(air_aa_may_alias(known(0, 8), known(4, 8)));
  assert(air_aa_may_alias(known(-8, 8), known(-8, 8)));
}

static void test_frame_range(void) {
  AirValue v[5] = {
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-16},
    {.op = AIR_LOAD, .type = AIR_I64, .a = 0, .aux = 8},
    {.op = AIR_LOAD, .type = AIR_I64, .a = 0, .aux = 3},
    {.op = AIR_STORE, .type = AIR_I64, .a = 0, .b = 1, .aux = 4},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
  };
  AirFunction f = {0};
  f.v = v;
  f.nv = 5;
  AirFrameRange r;

  assert(air_aa_frame_range(&f, 0, 8, &r));
  assert(r.known && r.offset == -16 && r.width == 8);
  /* Width must be a native access width. */
  assert(!air_aa_frame_range(&f, 0, 3, &r));
  assert(!air_aa_frame_range(&f, 0, 0, &r));
  /* Out-of-range values and non-frame values are unknown. */
  assert(!air_aa_frame_range(&f, 5, 8, &r));
  assert(!air_aa_frame_range(&f, 4, 8, &r));
  /* Load/store width comes from aux & 15. */
  assert(air_aa_mem_range(&f, 1, &r));
  assert(r.offset == -16 && r.width == 8);
  assert(!air_aa_mem_range(&f, 2, &r));
  assert(air_aa_mem_range(&f, 3, &r));
  assert(r.width == 4);
  assert(!air_aa_mem_range(&f, 4, &r));
}

static void test_derive_use(void) {
  AirValue v = {0};

  v.op = AIR_ADD;
  assert(air_aa_derive_use(&v, 1, 1, 0) == AIR_AA_USE_ESCAPE);
  assert(air_aa_derive_use(&v, 1, 0, 0) == AIR_AA_USE_DERIVED);
  assert(air_aa_derive_use(&v, 0, 1, 0) == AIR_AA_USE_DERIVED);

  v.op = AIR_SUB;
  assert(air_aa_derive_use(&v, 0, 1, 0) == AIR_AA_USE_ESCAPE);
  assert(air_aa_derive_use(&v, 1, 0, 0) == AIR_AA_USE_DERIVED);

  v.op = AIR_SELECT;
  assert(air_aa_derive_use(&v, 1, 0, 0) == AIR_AA_USE_ESCAPE);
  assert(air_aa_derive_use(&v, 0, 1, 0) == AIR_AA_USE_DERIVED);

  /* Address-only uses keep the pointer contained. */
  v.op = AIR_LOAD;
  assert(air_aa_derive_use(&v, 1, 0, 0) == AIR_AA_USE_NONE);
  v.op = AIR_BOUNDS_CHECK;
  assert(air_aa_derive_use(&v, 1, 0, 0) == AIR_AA_USE_NONE);
  v.op = AIR_MEMCPY_SMALL;
  assert(air_aa_derive_use(&v, 1, 1, 0) == AIR_AA_USE_NONE);

  /* Storing a derived pointer as data escapes; using it as the address does not. */
  v.op = AIR_STORE;
  assert(air_aa_derive_use(&v, 1, 0, 0) == AIR_AA_USE_NONE);
  assert(air_aa_derive_use(&v, 0, 1, 0) == AIR_AA_USE_ESCAPE);
  v.op = AIR_ATOMIC_CAS;
  assert(air_aa_derive_use(&v, 0, 0, 1) == AIR_AA_USE_ESCAPE);

  /* Any other consumer may leak the address. */
  v.op = AIR_VSET;
  assert(air_aa_derive_use(&v, 1, 0, 0) == AIR_AA_USE_ESCAPE);
}

static void test_escape_operands(void) {
  AirValue v = {0};
  v.op = AIR_ADD;
  assert(air_aa_escape_operands(&v, 1, 1, 0) == 3);
  assert(air_aa_escape_operands(&v, 1, 0, 0) == 0);
  v.op = AIR_SUB;
  assert(air_aa_escape_operands(&v, 0, 1, 0) == 2);
  v.op = AIR_STORE;
  /* The address operand does not escape; the stored value does. */
  assert(air_aa_escape_operands(&v, 1, 0, 0) == 0);
  assert(air_aa_escape_operands(&v, 0, 1, 0) == 2);
  v.op = AIR_ATOMIC_CAS;
  assert(air_aa_escape_operands(&v, 0, 1, 1) == 6);
  v.op = AIR_VSET;
  assert(air_aa_escape_operands(&v, 1, 0, 1) == 5);
}

static void test_call_effects(void) {
  AirCall c = {0};
  assert(air_aa_call_may_read_frame(&c));
  assert(air_aa_call_may_write_frame(&c));
  c.frame_read_only = 1;
  /* Read-only constrains writes, not reads. */
  assert(air_aa_call_may_read_frame(&c));
  assert(!air_aa_call_may_write_frame(&c));
  /* A missing descriptor is conservatively clobbering. */
  assert(air_aa_call_may_write_frame(NULL));
}

int main(void) {
  test_overlap();
  test_equal();
  test_contains();
  test_may_alias();
  test_frame_range();
  test_derive_use();
  test_escape_operands();
  test_call_effects();
  puts("air_aa: ok");
  return 0;
}
