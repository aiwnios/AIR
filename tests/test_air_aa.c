/* Unit tests for the shared frame-range alias query (include/air/air_aa.h). */
#undef NDEBUG
#include "air/air_aa.h"
#include "air/block_aa.h"
#include "air/block_sched.h"
#include "air/pass_state.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>

static AirFrameRange known(int64_t offset, uint32_t width) {
  return (AirFrameRange){offset, width, 1};
}

/* A native memory contract is not a frontend spelling or a selector.
 * Only fixed byte spans are available to wide frame/alias proofs. */
static void test_memory_contract(void) {
  static const struct {
    AirOp op;
    int aux;
    unsigned arity, reads, writes, extent, result;
  } cases[] = {
    {AIR_MEMORY,AIR_MEM_COPY_SNAPSHOT<<8,2,2,1,AIR_MEM_EXTENT_FIXED,AIR_MEM_RESULT_DST},
    {AIR_MEMORY,AIR_MEM_FILL_BYTE<<8,1,0,1,AIR_MEM_EXTENT_FIXED,AIR_MEM_RESULT_DST},
    {AIR_MEMORY,AIR_MEM_COMPARE_DIFFERENT<<8,2,3,0,AIR_MEM_EXTENT_FIXED,AIR_MEM_RESULT_DIFFERENT},
    {AIR_MEMCHR,0,3,1,0,AIR_MEM_EXTENT_BOUNDED,AIR_MEM_RESULT_MATCH},
    {AIR_STRLEN,0,1,1,0,AIR_MEM_EXTENT_NUL,AIR_MEM_RESULT_LENGTH}
  };
  assert(!air_memory_contract(AIR_ADD, 0));
  for(int mode=-1;mode<=1024;mode++){
    int valid=mode==256 || (mode>=512 && mode<=767) || mode==768;
    assert(air_memory_mode_valid(mode)==valid);
    assert(!!air_memory_contract(AIR_MEMORY,mode)==valid);
    assert((air_mode_arity(AIR_MEMORY,mode)>=0)==valid);
  }
  for (unsigned k=0;k<sizeof cases/sizeof *cases;k++) {
    const AirMemoryContract *spec=air_memory_contract(cases[k].op, cases[k].aux);
    assert(spec && spec->arity==cases[k].arity &&
           spec->read_mask==cases[k].reads && spec->write_mask==cases[k].writes &&
           spec->extent==cases[k].extent && spec->result==cases[k].result);
    assert(air_memory_writes(cases[k].op, cases[k].aux)==(int)cases[k].writes);
    assert(air_mode_arity(cases[k].op, cases[k].aux)==(int)spec->arity);
    assert(air_mode_has_side_effect(cases[k].op, cases[k].aux)==(int)spec->write_mask);
    for (unsigned size=0;size<=129;size++) {
      AirValue v={.op=cases[k].op,.aux=cases[k].aux,.type=AIR_U64,.a=11,.b=29,.c=33,.imm=size};
      unsigned ra[3], rw[3], nr=0, wa=0, ww=0;
      int hw=0, ok=cases[k].extent==AIR_MEM_EXTENT_FIXED && size && size<=128;
      assert(air_memory_fixed_size(&v,spec)==(ok?size:0));
      assert(air_aa_wide_op_raw(NULL,&v,ra,rw,&nr,&wa,&ww,&hw)==ok);
      if (!ok) continue;
      assert(hw==(int)cases[k].writes);
      if (hw) assert(wa==11 && ww==size);
      unsigned i=0;
      if (cases[k].reads&1) {assert(ra[i]==11 && rw[i]==size); i++;}
      if (cases[k].reads&2) {assert(ra[i]==29 && rw[i]==size); i++;}
      assert(nr==i);
    }
    AirValue malformed={.op=cases[k].op,.aux=cases[k].aux,.imm=UINT64_C(0x100000001)};
    assert(!air_memory_fixed_size(&malformed,spec));
    unsigned ra[3], rw[3];
    assert(!air_aa_wide_op_raw(NULL,&malformed,ra,rw,NULL,NULL,NULL,NULL));
  }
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
  v.op = AIR_MEMORY; v.aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0);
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


/* ---- Pointer-root facts ------------------------------------------------- */

typedef struct {
  AirValue v[48];
  unsigned nv;
  AirCall calls[4];
  AirCallArg args[8];
  AirBlock blocks[2];
  uint8_t pf64[8];
  uint8_t prestrict[8];
  AirFunction f;
} AaFixture;

static AaFixture *fx_new(unsigned nparams) {
  AaFixture *x = calloc(1, sizeof *x);
  assert(x);
  x->f.v = x->v;
  x->f.block = x->blocks;
  x->f.calls = x->calls;
  x->f.call_args = x->args;
  x->f.ncalls = AIR_ARRAY_COUNT(x->calls);
  x->f.ncall_args = AIR_ARRAY_COUNT(x->args);
  x->f.param_f64 = x->pf64;
  x->f.param_restrict = x->prestrict;
  x->f.argc = nparams;
  x->f.param_cap = 8;
  x->f.nb = 1;
  x->blocks[0] = (AirBlock){0, 0, 0, 0, AIR_NEXT, 0};
  return x;
}

static unsigned fx_emit(AaFixture *x, AirValue v) {
  assert(x->nv < AIR_ARRAY_COUNT(x->v));
  x->v[x->nv] = v;
  x->blocks[0].end = ++x->nv;
  x->f.nv = x->nv;
  return x->nv - 1;
}

static unsigned fx_imm(AaFixture *x, uint64_t n) {
  return fx_emit(x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = n});
}

/* Two restrict params, one home each, a load of each, and a store through
 * each root. Distinct clean roots must not alias a store; two reads may. */
static void test_facts_disjoint(void) {
  AaFixture *x = fx_new(2);
  x->prestrict[0] = x->prestrict[1] = 1;
  unsigned a0 = fx_emit(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0});
  unsigned a1 = fx_emit(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 1});
  unsigned ha = fx_emit(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8});
  unsigned hb = fx_emit(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-16});
  fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = ha, .b = a0, .aux = 8});
  fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = hb, .b = a1, .aux = 8});
  unsigned pa = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = ha, .aux = 8});
  unsigned pb = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = hb, .aux = 8});
  unsigned z = fx_imm(x, 7);
  unsigned st = fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = pa, .b = z, .aux = 8});
  unsigned ld = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = pb, .aux = 8});
  unsigned i8 = fx_imm(x, 8), i4 = fx_imm(x, 4);
  unsigned q8 = fx_emit(x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = pa, .b = i8});
  unsigned st8 = fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = q8, .b = z, .aux = 8});
  unsigned q4 = fx_emit(x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = pa, .b = i4});
  unsigned st4 = fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = q4, .b = z, .aux = 8});
  unsigned ldpa = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = pa, .aux = 8});

  AirAaFacts facts;
  assert(air_aa_facts_build(&x->f, &facts));
  assert(facts.nroots == 2);
  assert(air_aa_facts_root(&facts, pa) == 1 && air_aa_facts_clean(&facts, 1));
  assert(air_aa_facts_root(&facts, pb) == 2 && air_aa_facts_clean(&facts, 2));
  assert(air_aa_facts_exact(&facts, q8) && air_aa_facts_offset(&facts, q8) == 8);

  AirAaAccess sa, lb, la, s8, s4;
  assert(air_aa_access(&facts, &x->f, st, &sa));
  assert(air_aa_access(&facts, &x->f, ld, &lb));
  assert(air_aa_access(&facts, &x->f, ldpa, &la));
  assert(air_aa_access(&facts, &x->f, st8, &s8));
  assert(air_aa_access(&facts, &x->f, st4, &s4));
  /* Store through root a vs read through root b: disjoint. */
  assert(!air_aa_access_may_alias(&facts, &sa, &lb));
  /* Two reads: never disjoint without an offset proof. */
  assert(air_aa_access_may_alias(&facts, &la, &lb));
  /* Same root, disjoint constant offsets. */
  assert(!air_aa_access_may_alias(&facts, &s8, &la));
  /* Same root, overlapping constant offsets. */
  assert(air_aa_access_may_alias(&facts, &s4, &la));
  air_aa_facts_dispose(&facts);
  free(x);
}

/* Passing the pointer to a call must revoke the permission. */
static void test_facts_escape(void) {
  AaFixture *x = fx_new(2);
  x->prestrict[0] = x->prestrict[1] = 1;
  unsigned a0 = fx_emit(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0});
  unsigned a1 = fx_emit(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 1});
  unsigned ha = fx_emit(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8});
  unsigned hb = fx_emit(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-16});
  fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = ha, .b = a0, .aux = 8});
  fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = hb, .b = a1, .aux = 8});
  unsigned pa = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = ha, .aux = 8});
  unsigned pb = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = hb, .aux = 8});
  unsigned z = fx_imm(x, 1);
  unsigned st = fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = pa, .b = z, .aux = 8});
  unsigned ld = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = pb, .aux = 8});
  x->calls[0] = (AirCall){.arg_start = 0, .nargs = 1, .is_short = 1};
  x->args[0].val = pa;
  fx_emit(x, (AirValue){.op = AIR_CALL, .type = AIR_U64, .aux = 0});

  AirAaFacts facts;
  assert(air_aa_facts_build(&x->f, &facts));
  assert(!air_aa_facts_clean(&facts, 1));
  assert(air_aa_facts_clean(&facts, 2));
  AirAaAccess sa, lb;
  assert(air_aa_access(&facts, &x->f, st, &sa));
  assert(air_aa_access(&facts, &x->f, ld, &lb));
  /* The escaped root is unknown now: conservative alias. */
  assert(air_aa_access_may_alias(&facts, &sa, &lb));
  air_aa_facts_dispose(&facts);
  free(x);
}

/* Without restrict facts every access is unknown and aliases everything. */
static void test_facts_unknown(void) {
  AaFixture *x = fx_new(2);
  unsigned a0 = fx_emit(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0});
  unsigned ha = fx_emit(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8});
  fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = ha, .b = a0, .aux = 8});
  unsigned pa = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = ha, .aux = 8});
  unsigned z = fx_imm(x, 1);
  unsigned st = fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = pa, .b = z, .aux = 8});
  unsigned ld = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = pa, .aux = 8});
  AirAaFacts facts;
  assert(air_aa_facts_build(&x->f, &facts));
  assert(air_aa_facts_root(&facts, pa) == 0);
  AirAaAccess sa, lb;
  assert(air_aa_access(&facts, &x->f, st, &sa));
  assert(air_aa_access(&facts, &x->f, ld, &lb));
  assert(air_aa_access_may_alias(&facts, &sa, &lb));
  air_aa_facts_dispose(&facts);
  free(x);
}

/* An access overlapping the restrict home invalidates it even when its
 * offset differs from the home's; a merely adjacent access must not. */
static void test_home_overlap_revokes(void) {
  AaFixture *x = fx_new(1);
  x->prestrict[0] = 1;
  unsigned a0 = fx_emit(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0});
  unsigned ha = fx_emit(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8});
  fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = ha, .b = a0, .aux = 8});
  unsigned h4 = fx_emit(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-4});
  unsigned z = fx_imm(x, 0);
  /* 4-byte store covering home+4..home+8: overlaps the pointer. */
  fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U32, .a = h4, .b = z, .aux = 4});
  unsigned pa = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = ha, .aux = 8});
  AirAaFacts facts;
  assert(air_aa_facts_build(&x->f, &facts));
  assert(air_aa_facts_root(&facts, pa) == 0);
  air_aa_facts_dispose(&facts);
  free(x);

  /* Touching but disjoint (home+8) keeps the home attributable. */
  x = fx_new(1);
  x->prestrict[0] = 1;
  a0 = fx_emit(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0});
  ha = fx_emit(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8});
  fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = ha, .b = a0, .aux = 8});
  unsigned h8 = fx_emit(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = 0});
  z = fx_imm(x, 0);
  fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = h8, .b = z, .aux = 8});
  pa = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = ha, .aux = 8});
  assert(air_aa_facts_build(&x->f, &facts));
  assert(air_aa_facts_root(&facts, pa) == 1);
  air_aa_facts_dispose(&facts);
  free(x);
}

/* imm - restrict_ptr is not a pointer into the object: the facts must stay
 * unknown (air_aa.h classifies a derived SUB second operand as an escape).
 * ptr - imm stays a derived, exact pointer. */
static void test_facts_sub_imm_pointer(void) {
  AaFixture *x = fx_new(1);
  x->prestrict[0] = 1;
  unsigned a0 = fx_emit(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0});
  unsigned ha = fx_emit(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8});
  fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = ha, .b = a0, .aux = 8});
  unsigned pa = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = ha, .aux = 8});
  unsigned k = fx_imm(x, 1000);
  unsigned q = fx_emit(x, (AirValue){.op = AIR_SUB, .type = AIR_U64, .a = k, .b = pa});
  unsigned pm = fx_emit(x, (AirValue){.op = AIR_SUB, .type = AIR_U64, .a = pa, .b = k});
  AirAaFacts facts;
  assert(air_aa_facts_build(&x->f, &facts));
  assert(air_aa_facts_root(&facts, q) == 0);
  assert(air_aa_facts_root(&facts, pm) == 1 && air_aa_facts_exact(&facts, pm) &&
         air_aa_facts_offset(&facts, pm) == (int64_t)-1000);
  air_aa_facts_dispose(&facts);
  free(x);
}

/* The documented gap: a redundant load across a store through another clean
 * restrict root is eliminated, and is not eliminated when the root escapes
 * or when the pointer is not restrict. */
static unsigned fx_load_pair(AaFixture *x, int restrict_a, int escape_a) {
  x->prestrict[0] = (uint8_t)restrict_a;
  x->prestrict[1] = 1;
  unsigned a0 = fx_emit(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0});
  unsigned a1 = fx_emit(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 1});
  unsigned ha = fx_emit(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8});
  unsigned hb = fx_emit(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-16});
  fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = ha, .b = a0, .aux = 8});
  fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = hb, .b = a1, .aux = 8});
  unsigned pa = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = ha, .aux = 8});
  unsigned pb = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = hb, .aux = 8});
  unsigned first = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = pa, .aux = 8});
  unsigned z = fx_imm(x, 1);
  fx_emit(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = pb, .b = z, .aux = 8});
  if (escape_a) {
    x->calls[0] = (AirCall){.arg_start = 0, .nargs = 1, .is_short = 1};
    x->args[0].val = pa;
    fx_emit(x, (AirValue){.op = AIR_CALL, .type = AIR_U64, .aux = 0});
  }
  unsigned second = fx_emit(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = pa, .aux = 8});
  unsigned add = fx_emit(x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = second, .b = second});
  return first | (add << 8) | (second << 16);
}

static void test_load_elimination(void) {
  /* restrict + no escape: forward. */
  AaFixture *x = fx_new(2);
  unsigned enc = fx_load_pair(x, 1, 0);
  unsigned first = enc & 255, add = (enc >> 8) & 255, second = (enc >> 16) & 255;
  AirAaFacts facts;
  assert(air_aa_facts_build(&x->f, &facts));
  unsigned forwarded = 0;
  assert(air_aa_eliminate_redundant_loads(&x->f, &facts, &forwarded));
  /* pa/pb forward from entry spills ha/hb (+2) and second forwards from first (+1). */
  assert(forwarded == 3);
  assert(x->f.v[second].op == AIR_NOP);
  assert(x->f.v[add].a == first && x->f.v[add].b == first);
  air_aa_facts_dispose(&facts);
  free(x);

  /* restrict but escaped: keep second (entry spills ha/hb still forward). */
  x = fx_new(2);
  enc = fx_load_pair(x, 1, 1);
  second = (enc >> 16) & 255;
  assert(air_aa_facts_build(&x->f, &facts));
  forwarded = 0;
  assert(air_aa_eliminate_redundant_loads(&x->f, &facts, &forwarded));
  assert(forwarded == 2);
  assert(x->f.v[second].op == AIR_LOAD);
  air_aa_facts_dispose(&facts);
  free(x);

  /* no restrict: the store through the other pointer may alias. */
  x = fx_new(2);
  enc = fx_load_pair(x, 0, 0);
  second = (enc >> 16) & 255;
  assert(air_aa_facts_build(&x->f, &facts));
  forwarded = 0;
  assert(air_aa_eliminate_redundant_loads(&x->f, &facts, &forwarded));
  assert(forwarded == 2);
  assert(x->f.v[second].op == AIR_LOAD);
  air_aa_facts_dispose(&facts);
  free(x);
}

/* The scheduler consumes the same facts: a memory edge between a store and a
 * load through distinct clean restrict roots is dropped and counted. */
static void test_sched_uses_facts(void) {
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},   /* 0 */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},   /* 1 */
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8},  /* 2 */
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-16}, /* 3 */
    {.op = AIR_STORE, .type = AIR_U64, .a = 2, .b = 0, .aux = 8},  /* 4 */
    {.op = AIR_STORE, .type = AIR_U64, .a = 3, .b = 1, .aux = 8},  /* 5 */
    {.op = AIR_LOAD, .type = AIR_U64, .a = 2, .aux = 8},           /* 6 */
    {.op = AIR_LOAD, .type = AIR_U64, .a = 3, .aux = 8},           /* 7 */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},                    /* 8 */
    {.op = AIR_STORE, .type = AIR_U64, .a = 6, .b = 8, .aux = 8},  /* 9 */
    {.op = AIR_LOAD, .type = AIR_U64, .a = 7, .aux = 8},           /* 10 */
    {.op = AIR_ADD, .type = AIR_U64, .a = 6, .b = 10},             /* 11 */
  };
  AirBlock blk = {.start = 0, .end = 12, .exit = AIR_RET, .result = 11};
  uint8_t pf64[2] = {0, 0}, prestrict[2] = {1, 1};
  AirFunction f = {
    .v = v, .nv = 12, .vcap = 12, .block = &blk, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .param_restrict = prestrict, .argc = 2,
    .x64_opt_flags = AIR_X64_OPT_STRICT_ALIAS,
  };
  AirSchedStats st = {0};
  assert(air_valid(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FULL, &st));
  assert(st.aa_edges_skipped > 0);
  assert(air_valid(&f));

  /* Knob off: same function, no fact-based skips. */
  AirValue v2[12];
  memcpy(v2, v, sizeof v);
  AirFunction f2 = f;
  f2.v = v2;
  f2.x64_opt_flags = 0;
  AirSchedStats st2 = {0};
  assert(air_schedule(&f2, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FULL, &st2));
  assert(st2.aa_edges_skipped == 0);
}

/* The signed byte offset attached to a restrict root is proof metadata;
 * the AIR expression itself is unsigned and need not dereference anything. */
static void test_restrict_subtract_limits(void) {
  static const struct { int64_t base, delta; int exact; int64_t value; } edges[] = {
    {0,INT64_MIN,0,0}, {-1,INT64_MIN,1,INT64_MAX}, {INT64_MIN,INT64_MIN,1,0},
    {INT64_MIN,1,0,0}, {INT64_MAX,-1,0,0}, {INT64_MAX,INT64_MAX,1,0},
    {0,INT64_MAX,1,-INT64_MAX}, {INT64_MIN,0,1,INT64_MIN}, {2,3,1,-1}
  };
  for (unsigned j=0;j<AIR_ARRAY_COUNT(edges);++j) {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=(uint64_t)edges[j].base},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=(uint64_t)edges[j].delta},
      {.op=AIR_SUB,.type=AIR_U64,.a=2,.b=3},
    };
    AirBlock b={.end=5,.exit=AIR_RET,.result=4};uint8_t pf[1]={0},rr[1]={1};
    AirFunction f={.v=v,.nv=5,.vcap=5,.block=&b,.nb=1,.bcap=1,.argc=1,
                   .param_f64=pf,.param_restrict=rr};
    AirAaFacts aa={0};
    assert(air_valid(&f) && air_aa_facts_build(&f,&aa));
    assert(air_aa_facts_root(&aa,4)==1 && air_aa_facts_exact(&aa,4)==edges[j].exact);
    if (edges[j].exact) assert(air_aa_facts_offset(&aa,4)==edges[j].value);
    air_aa_facts_dispose(&aa);
  }
}

/* Both sides of the bitset DSE cutoff must keep a store feeding an
 * implicit read. With no intervening read, eliminating it remains legal. */
static void test_private_dse_read_boundary(void) {
  for (unsigned nb=64;nb<=65;nb++) for (unsigned observes=0;observes<=1;observes++) {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64,.imm=0},
      {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8},
      {.op=AIR_STORE,.type=AIR_U64,.a=1,.b=0,.aux=8},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0x636261},
      {.op=AIR_STORE,.type=AIR_U64,.a=1,.b=3,.aux=8},
      {.op=observes ? AIR_STRLEN : AIR_IMM,.type=AIR_U64,.a=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0},
      {.op=AIR_STORE,.type=AIR_U64,.a=1,.b=6,.aux=8},
    };
    AirBlock b[65]={0};
    for (unsigned k=0;k<nb-1;k++) b[k].exit=AIR_NEXT;
    b[nb-1]=(AirBlock){.end=8,.exit=AIR_RET,.result=5};
    uint8_t pf[1]={0};
    AirFunction f={.argc=1,.param_f64=pf,.v=v,.nv=8,.vcap=8,.nb=nb,
                   .bcap=65,.block=b,.frame_size=8,.cir_frame_private=1};
    AirAaFacts aa={0}; unsigned removed=0;
    assert(air_valid(&f) && air_aa_facts_build(&f,&aa) && aa.frame_no_escape);
    assert(air_aa_eliminate_redundant_loads(&f,&aa,&removed));
    assert(air_valid(&f) && (v[4].op==AIR_STORE)==(int)observes);
    air_aa_facts_dispose(&aa);
  }
  assert(air_mode_may_read_memory(AIR_MEMCHR, 0) && air_mode_may_read_memory(AIR_CUSE, 0));
  assert(air_mode_may_read_memory(AIR_X64_V256_MOVEMASK, 0) && air_mode_may_read_memory(AIR_SVEC_LOAD, 0));
  assert(air_mode_may_read_memory(AIR_BYTE_XLAT, 0) && air_mode_may_read_memory(AIR_OP_COUNT, 0));
  assert(!air_mode_may_read_memory(AIR_MUL, 0) && !air_mode_may_read_memory(AIR_PREFETCH, 0));
}
/* The e-graph folds p + 0, placing a later p argument at the ID which
 * formerly named restrict q. Using q's old root would let an 8-byte load
 * of *p issue before an overlapping 4-byte store to *p. */
static void test_sched_renumbered_alias_facts(void) {
  for (int cached = 0; cached < 2; ++cached) {
    AirValue v[] = {
      {.op=AIR_ARG, .type=AIR_U64, .imm=0},
      {.op=AIR_IMM, .type=AIR_U64, .imm=0},
      {.op=AIR_ARG, .type=AIR_U64, .imm=1},
      {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=1},
      {.op=AIR_ARG, .type=AIR_U64, .imm=0},
      {.op=AIR_ARG, .type=AIR_U64, .imm=2},
      {.op=AIR_ARG, .type=AIR_U64, .imm=3},
      {.op=AIR_MUL, .type=AIR_U64, .a=5, .b=6},
      {.op=AIR_STORE, .type=AIR_U64, .a=3, .b=7, .aux=4},
      {.op=AIR_LOAD, .type=AIR_U64, .a=4, .aux=8},
    };
    AirBlock b = {.end=10, .exit=AIR_RET, .result=9};
    uint8_t pf[4] = {0}, restricts[4] = {1,1,0,0};
    AirFunction f = {.v=v,.nv=10,.vcap=10,.block=&b,.nb=1,.bcap=1,
                     .argc=4,.param_f64=pf,.param_restrict=restricts,.is_aot=1,
                     .x64_opt_flags=AIR_X64_OPT_STRICT_ALIAS};
    AirPassState ps; air_pass_state_init(&ps, &f);
    AirSchedTarget t=air_sched_target_default(AIR_TARGET_RV64);
    if (cached) t.pass_state=&ps;
    AirSchedStats st={0};
    assert(air_valid(&f) && air_schedule_with_target(&f,NULL,&t,AIR_SCHED_MODE_EGRAPH,&st));
    assert(air_valid(&f) && st.egraph_nodes_saved && b.result < b.end);
    unsigned store=b.end, load=b.end;
    for (unsigned j=0;j<b.end;j++) {
      if (v[j].op==AIR_STORE) store=j;
      if (v[j].op==AIR_LOAD) load=j;
    }
    assert(store < load && load == b.result);
    air_pass_state_dispose(&ps);
  }
}

/* Non-escaping constant-offset frame accesses are proven disjoint from
 * non-frame pointers, while escaping frame pointers stay may-alias. */
static void test_frame_no_escape(void) {
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},                    /* 0: ptr */
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8},  /* 1: local */
    {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8},           /* 2: *ptr */
    {.op = AIR_STORE, .type = AIR_U64, .a = 1, .b = 2, .aux = 8},  /* 3: local=*ptr */
    {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8},           /* 4: *ptr again */
    {.op = AIR_ADD, .type = AIR_U64, .a = 2, .b = 4},              /* 5 */
  };
  AirBlock blk = {.start = 0, .end = 6, .exit = AIR_RET, .result = 5};
  AirFunction f = {.v = v, .nv = 6, .vcap = 6, .block = &blk, .nb = 1, .bcap = 1, .argc = 1};
  AirAaFacts facts = {0};
  assert(air_aa_facts_build(&f, &facts));
  assert(facts.frame_no_escape == 1);
  AirAaAccess a_ptr, a_loc;
  assert(air_aa_access(&facts, &f, 2, &a_ptr));
  assert(air_aa_access(&facts, &f, 3, &a_loc));
  assert(air_aa_access_disjoint(&a_ptr, &a_loc) == 1);
  unsigned fwd = 0;
  assert(air_aa_eliminate_redundant_loads(&f, &facts, &fwd));
  assert(fwd == 1);
  assert(f.v[4].op == AIR_NOP);
  air_aa_facts_dispose(&facts);

  /* Escaping frame address (stored through *ptr) must stay may-alias. */
  AirValue v2[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},                    /* 0: ptr */
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8},  /* 1: local */
    {.op = AIR_STORE, .type = AIR_U64, .a = 0, .b = 1, .aux = 8},  /* 2: *ptr = &local */
    {.op = AIR_LOAD, .type = AIR_U64, .a = 1, .aux = 8},           /* 3: local */
  };
  AirBlock blk2 = {.start = 0, .end = 4, .exit = AIR_RET, .result = 3};
  AirFunction f2 = {.v = v2, .nv = 4, .vcap = 4, .block = &blk2, .nb = 1, .bcap = 1, .argc = 1};
  assert(air_aa_facts_build(&f2, &facts));
  assert(facts.frame_no_escape == 0);
  assert(air_aa_access(&facts, &f2, 2, &a_ptr));
  assert(air_aa_access(&facts, &f2, 3, &a_loc));
  assert(air_aa_access_disjoint(&a_ptr, &a_loc) == 0);
  air_aa_facts_dispose(&facts);
}

static void test_v128_explicit_ranges(void) {
  AirValue vals[]={
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32},
    {.op=AIR_V128_LOAD,.type=AIR_SVEC,.vec_bytes=16,.a=0},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-16},
    {.op=AIR_V128_STORE,.type=AIR_U64,.a=2,.b=1},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-24},
    {.op=AIR_LOAD,.type=AIR_U64,.a=4,.aux=8,.imm=2},
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_V128_LOAD,.type=AIR_SVEC,.vec_bytes=16,.a=6},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8},
    {.op=AIR_V128_STORE,.type=AIR_U64,.a=8,.b=1},
    {.op=AIR_V256_LANE_MEM,.type=AIR_U64,.a=0,.b=2,.c=4},
    {.op=AIR_VGET,.type=AIR_SVEC,.vec_bytes=16,.imm=1}
  };
  AirFunction f={.v=vals,.nv=sizeof vals/sizeof vals[0],.frame_size=32};
  AirAaAccess a,b,c;
  assert(!air_aa_access(NULL,&f,1,&a)); /* OFF exactly as before */
  f.x64_opt_flags=AIR_X64_OPT_VECTOR_AA;
  assert(air_aa_access(NULL,&f,1,&a)&&a.width==16&&!a.is_store&&!a.type_tag);
  assert(air_aa_access(NULL,&f,3,&b)&&b.width==16&&b.is_store&&!b.type_tag);
  assert(air_aa_access_disjoint(&a,&b));
  assert(air_aa_access(NULL,&f,5,&c)&&c.width==8&&c.type_tag==2);
  assert(!air_aa_access_disjoint(&a,&c)); /* overlapping upper vector lane */
  assert(air_aa_access_disjoint(&b,&c));
  assert(!air_aa_access(NULL,&f,7,&c)); /* arbitrary pointer */
  assert(!air_aa_access(NULL,&f,9,&c)); /* 16 bytes exceed the declared frame */
  assert(!air_aa_access(NULL,&f,10,&c)); /* multi-address recipe */
  assert(!air_aa_access(NULL,&f,11,&c)); /* named home, not pointer memory */
}
/* The scheduler sees the explicit footprint; the off arm cannot release
 * these edges since vector accesses had no frame interval. */
static void test_v128_schedule(void) {
  const AirValue seed[]={
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32},
    {.op=AIR_V128_LOAD,.type=AIR_SVEC,.vec_bytes=16,.a=0},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-16},
    {.op=AIR_V128_STORE,.type=AIR_U64,.a=2,.b=1},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-24},
    {.op=AIR_LOAD,.type=AIR_U64,.a=4,.aux=8}
  };
  unsigned edges[2]={0};
  for(unsigned arm=0;arm<2;arm++){
    AirValue v[sizeof seed/sizeof seed[0]];memcpy(v,seed,sizeof seed);
    AirBlock bb={.start=0,.end=sizeof seed/sizeof seed[0],.exit=AIR_RET,.result=5};
    AirFunction f={.v=v,.nv=sizeof seed/sizeof seed[0],.vcap=sizeof seed/sizeof seed[0],
                   .block=&bb,.nb=1,.bcap=1,.frame_size=32,
                   .x64_opt_flags=AIR_X64_OPT_STRICT_ALIAS|(arm?AIR_X64_OPT_VECTOR_AA:0)};
    AirSchedStats stats={0};
    assert(air_valid(&f));
    assert(air_schedule(&f,NULL,AIR_TARGET_X64_SYSV,AIR_SCHED_MODE_FULL,&stats));
    assert(air_valid(&f));
    edges[arm]=stats.aa_edges_skipped;
  }
  assert(edges[1]>edges[0]);
}
static void test_c_scalar_classes(void){
  uint32_t i=AIR_AA_C_SCALAR_TAG|AIR_AA_C_INT32;
  uint32_t j=AIR_AA_C_SCALAR_TAG|AIR_AA_C_INT64;
  uint32_t d=AIR_AA_C_SCALAR_TAG|AIR_AA_C_FLOAT64;
  assert(!air_aa_type_disjoint(i,j));
  assert(!air_aa_type_disjoint(i,d)); /* unknown allocation effective type */
  assert(air_aa_type_disjoint(i|AIR_AA_C_DECLARED,j));
  assert(air_aa_type_disjoint(i|AIR_AA_C_DECLARED,d));
  assert(!air_aa_type_disjoint(i|AIR_AA_C_DECLARED,i)); /* signed counterparts */
  assert(!air_aa_type_disjoint(i|AIR_AA_C_DECLARED,0)); /* char, union, may_alias */
  assert(!air_aa_type_disjoint(i|AIR_AA_C_DECLARED,2)); /* legacy namespace */
  assert(air_aa_type_disjoint(1,2)); /* existing producer contract */
}
static void test_wide_op_aa_and_dse(void) {
  /* 1. Multi-footprint wide ops (V256_LANE_MEM, V128_LANE_MEM, MEMCPY_SMALL)
   *    on clean restrict roots + frame ranges, plus scheduler MEM_RMW edge
   *    skipping across disjoint unrolled 32B chunks. */
  AaFixture *x = fx_new(3);
  x->prestrict[0] = x->prestrict[1] = x->prestrict[2] = 1;
  x->f.x64_opt_flags = AIR_X64_OPT_STRICT_ALIAS | AIR_X64_OPT_VECTOR_AA;
  unsigned a0 = fx_emit(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0});
  unsigned a1 = fx_emit(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 1});
  unsigned a2 = fx_emit(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 2});
  unsigned c32 = fx_imm(x, 32);
  unsigned d1 = fx_emit(x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = a0, .b = c32});
  unsigned s1 = fx_emit(x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = a1, .b = c32});
  unsigned t1 = fx_emit(x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = a2, .b = c32});
  unsigned v0 = fx_emit(x, (AirValue){.op = AIR_V256_LANE_MEM, .type = AIR_U64,
                                      .a = a0, .b = a1, .c = a2,
                                      .aux = AIR_LANE_FADD, .imm = 4});
  unsigned v1 = fx_emit(x, (AirValue){.op = AIR_V256_LANE_MEM, .type = AIR_U64,
                                      .a = d1, .b = s1, .c = t1,
                                      .aux = AIR_LANE_FADD, .imm = 4});
  x->blocks[0].exit = AIR_RET;
  x->blocks[0].result = v1;

  AirAaFacts facts = {0};
  assert(air_aa_facts_build(&x->f, &facts));
  AirAaAccess r0[3], w0, r1[3], w1;
  unsigned nr0 = 0, nr1 = 0;
  int hw0 = 0, hw1 = 0;
  assert(air_aa_wide_op_accesses(&facts, &x->f, v0, r0, &nr0, &w0, &hw0));
  assert(air_aa_wide_op_accesses(&facts, &x->f, v1, r1, &nr1, &w1, &hw1));
  assert(hw0 && hw1 && nr0 == 2 && nr1 == 2 && w0.width == 32 && w1.width == 32);
  /* Chunk 0 [0..32) and Chunk 1 [32..64) on clean restrict roots are disjoint. */
  assert(air_aa_access_disjoint(&w0, &w1));
  assert(air_aa_access_disjoint(&w0, &r1[0]));
  assert(air_aa_access_disjoint(&w0, &r1[1]));
  assert(air_aa_access_disjoint(&r0[0], &w1));
  assert(air_aa_access_disjoint(&r0[1], &w1));
  air_aa_facts_dispose(&facts);

  AirSchedStats st = {0};
  assert(air_valid(&x->f));
  assert(air_schedule(&x->f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FULL, &st));
  assert(st.aa_edges_skipped > 0);
  free(x);

  /* 2. RLE preserves cached scalar loads across disjoint wide V128_STORE /
   *    MEMCPY_SMALL, AND private-frame DSE never drops a frame store read by
   *    a wide V128_LOAD on the same frame interval. */
  AirValue v[] = {
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-32}, /* 0: vec slot [-32,-16) */
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-16}, /* 1: dst vec [-16,0) */
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-40}, /* 2: scalar [-40,-32) */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 42},                   /* 3 */
    {.op = AIR_STORE, .type = AIR_U64, .a = 0, .b = 3, .aux = 8},  /* 4: init [-32,-24) */
    {.op = AIR_LOAD, .type = AIR_U64, .a = 2, .aux = 8},           /* 5: load scalar */
    {.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0), .type = AIR_U64, .a = 1, .b = 0, .imm = 16}, /* 6: reads [-32,-16), writes [-16,0) */
    {.op = AIR_LOAD, .type = AIR_U64, .a = 2, .aux = 8},           /* 7: redundant scalar load across disjoint memcpy */
    {.op = AIR_ADD, .type = AIR_U64, .a = 5, .b = 7},              /* 8 */
  };
  AirBlock bb = {.start = 0, .end = 9, .exit = AIR_RET, .result = 8};
  AirFunction f = {.v = v, .nv = 9, .vcap = 9, .block = &bb, .nb = 1, .bcap = 1,
                   .frame_size = 40,
                   .x64_opt_flags = AIR_X64_OPT_STRICT_ALIAS | AIR_X64_OPT_VECTOR_AA};
  AirAaFacts f2 = {0};
  assert(air_aa_facts_build(&f, &f2));
  assert(f2.frame_no_escape == 1);
  unsigned fwd = 0;
  assert(air_aa_eliminate_redundant_loads(&f, &f2, &fwd));
  /* Redundant load [7] was forwarded across disjoint MEMCPY_SMALL [6]... */
  assert(fwd == 1 && f.v[7].op == AIR_NOP);
  /* ...and store [4] into [-32,-24) MUST survive because MEMCPY_SMALL [6] reads [-32,-16)! */
  assert(f.v[4].op == AIR_STORE);
  air_aa_facts_dispose(&f2);
}

/* CompCert-style copy equation transport across non-overlapping AIR_MEMORY copy
 * on compiler-proven frame intervals, plus overlapping negative control. */
static void test_memcpy_equation_transport(void) {
  AirValue v[] = {
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-32}, /* 0: src [-32,-16) */
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-16}, /* 1: dst [-16,0) */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 77},                   /* 2 */
    {.op = AIR_STORE, .type = AIR_U64, .a = 0, .b = 2, .aux = 8},  /* 3: src[0] = 77 */
    {.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0), .type = AIR_U64, .a = 1, .b = 0, .imm = 16}, /* 4: dst = src */
    {.op = AIR_LOAD, .type = AIR_U64, .a = 1, .aux = 8},           /* 5: load dst[0] -> fwd 77 */
  };
  AirBlock bb = {.start = 0, .end = 6, .exit = AIR_RET, .result = 5};
  AirFunction f = {.v = v, .nv = 6, .vcap = 6, .block = &bb, .nb = 1, .bcap = 1,
                   .frame_size = 32,
                   .x64_opt_flags = AIR_X64_OPT_STRICT_ALIAS | AIR_X64_OPT_VECTOR_AA};
  AirAaFacts facts = {0};
  assert(air_aa_facts_build(&f, &facts));
  unsigned fwd = 0;
  assert(air_aa_eliminate_redundant_loads(&f, &facts, &fwd));
  assert(fwd == 1 && f.v[5].op == AIR_NOP && bb.result == 2);
  air_aa_facts_dispose(&facts);

  /* Negative control: overlapping copy [-24,-8) <- [-32,-16) must NOT transport. */
  AirValue v2[] = {
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-32}, /* 0 */
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-24}, /* 1 */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 77},                   /* 2 */
    {.op = AIR_STORE, .type = AIR_U64, .a = 0, .b = 2, .aux = 8},  /* 3 */
    {.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0), .type = AIR_U64, .a = 1, .b = 0, .imm = 16}, /* 4: overlaps */
    {.op = AIR_LOAD, .type = AIR_U64, .a = 1, .aux = 8},           /* 5 */
  };
  AirBlock bb2 = {.start = 0, .end = 6, .exit = AIR_RET, .result = 5};
  AirFunction f2 = {.v = v2, .nv = 6, .vcap = 6, .block = &bb2, .nb = 1, .bcap = 1,
                    .frame_size = 32,
                    .x64_opt_flags = AIR_X64_OPT_STRICT_ALIAS | AIR_X64_OPT_VECTOR_AA};
  assert(air_aa_facts_build(&f2, &facts));
  fwd = 0;
  assert(air_aa_eliminate_redundant_loads(&f2, &facts, &fwd));
  assert(fwd == 0 && f2.v[5].op == AIR_LOAD);
  air_aa_facts_dispose(&facts);
}

/* Proven mem_read_only callees preserve RLE availability across AIR_CALL,
 * while ordinary calls still flush avail[]. */
static void test_readonly_callee_rle(void) {
  for (int ro = 0; ro < 2; ro++) {
    AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},                   /* 0: ptr */
      {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8},          /* 1: *ptr */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0x1000},              /* 2: callee */
      {.op = AIR_CALL, .type = AIR_U64, .a = 2, .aux = 0},          /* 3: call */
      {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8},          /* 4: *ptr again */
      {.op = AIR_ADD, .type = AIR_U64, .a = 1, .b = 4},             /* 5 */
    };
    AirCall call = {.nargs = 0, .mem_read_only = (uint8_t)ro, .frame_read_only = (uint8_t)ro};
    AirBlock bb = {.start = 0, .end = 6, .exit = AIR_RET, .result = 5};
    AirFunction f = {.v = v, .nv = 6, .vcap = 6, .block = &bb, .nb = 1, .bcap = 1,
                     .calls = &call, .ncalls = 1, .callcap = 1, .argc = 1};
    AirAaFacts facts = {0};
    assert(air_aa_facts_build(&f, &facts));
    unsigned fwd = 0;
    assert(air_aa_eliminate_redundant_loads(&f, &facts, &fwd));
    if (ro) assert(fwd == 1 && f.v[4].op == AIR_NOP);
    else assert(fwd == 0 && f.v[4].op == AIR_LOAD);
    air_aa_facts_dispose(&facts);
  }
}

/* A frame-only effect is distinct from readonly. A call may mutate
 * ordinary memory, but it does not kill a nonescaping private-frame load. */
static void test_frame_readonly_callee_rle(void) {
  for (int mode = 0; mode < 4; mode++) {
    unsigned ro = mode == 1;
    AirValue v[] = {
      {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8},
      {.op=AIR_ARG,.type=AIR_U64,.imm=0},
      {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8},
      {.op=AIR_LOAD,.type=AIR_U64,.a=1,.aux=8},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0x1000},
      {.op=AIR_CALL,.type=AIR_U64,.a=4,.aux=0},
      {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8},
      {.op=AIR_LOAD,.type=AIR_U64,.a=1,.aux=8},
      {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=6},
      {.op=AIR_ADD,.type=AIR_U64,.a=3,.b=7},
      {.op=AIR_ADD,.type=AIR_U64,.a=8,.b=9},
    };
    AirCallArg arg={.val=0};
    AirCall call={.nargs=mode==2, .sysv_ret_abi=mode==3 ? AIR_ABI_INTEGER : 0,
                  .sysv_ret_offset=mode==3 ? -8 : 0};
    AirCallEffect effect={.flags=mode ? AIR_CALL_EFF_NO_FRAME_WRITE : 0};
    AirBlock bb={.start=0,.end=11,.exit=AIR_RET,.result=10};
    AirFunction f={.v=v,.nv=11,.vcap=11,.block=&bb,.nb=1,.bcap=1,
      .calls=&call,.ncalls=1,.callcap=1,.argc=1,.frame_size=16,
      .call_args=&arg,.ncall_args=mode==2,
      .call_effects=&effect,.ncall_effects=1};
    AirAaFacts facts={0};
    assert(air_aa_facts_build(&f,&facts));
    assert(facts.frame_no_escape==(mode!=2));
    unsigned fwd=0;
    assert(air_aa_eliminate_redundant_loads(&f,&facts,&fwd));
    assert(fwd==(unsigned)ro && v[6].op==(ro ? AIR_NOP : AIR_LOAD));
    assert(v[7].op==AIR_LOAD);
    air_aa_facts_dispose(&facts);
  }
}

/* d.txt P1/P2: same-value RSE, backwards local full-overwrite DSE, and sparse
 * cross-block constant private-frame RLE (positive + negative controls). */
static void test_rse_dse_and_cross_block_const_rle(void) {
  /* 1. Same-value RSE: duplicate store of identical value (even across a read)
   *    is suppressed; storing different bits is preserved. */
  {
    AirValue v[] = {
      {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8},  /* 0 */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0x1234},               /* 1 */
      {.op = AIR_STORE, .type = AIR_U64, .a = 0, .b = 1, .aux = 8},  /* 2: store 0x1234 */
      {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8},           /* 3: read */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0x1234},               /* 4: same imm */
      {.op = AIR_STORE, .type = AIR_U64, .a = 0, .b = 4, .aux = 8},  /* 5: redundant -> NOP */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0x5678},               /* 6: diff imm */
      {.op = AIR_STORE, .type = AIR_U64, .a = 0, .b = 6, .aux = 8},  /* 7: different */
      {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8},           /* 8 */
      {.op = AIR_ADD, .type = AIR_U64, .a = 3, .b = 8},              /* 9 */
    };
    AirBlock bb = {.start = 0, .end = 10, .exit = AIR_RET, .result = 9};
    AirFunction f = {.v = v, .nv = 10, .vcap = 10, .block = &bb, .nb = 1, .bcap = 1,
                     .frame_size = 16};
    AirAaFacts facts = {0};
    assert(air_aa_facts_build(&f, &facts));
    unsigned fwd = 0;
    assert(air_aa_eliminate_redundant_loads(&f, &facts, &fwd));
    assert(f.v[5].op == AIR_NOP);
    assert(f.v[3].op == AIR_NOP && f.v[8].op == AIR_NOP);
    air_aa_facts_dispose(&facts);
  }

  /* 2. Backwards local full-overwrite DSE: overwritten store dropped, while
   *    partial overwrite and store observed by intervening read survive. */
  {
    AirValue v[] = {
      {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-16}, /* 0: slot A [-16,-8) */
      {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8},  /* 1: slot B [-8,0) */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 11},                   /* 2 */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 22},                   /* 3 */
      {.op = AIR_STORE, .type = AIR_U64, .a = 0, .b = 2, .aux = 8},  /* 4: DEAD full overwrite */
      {.op = AIR_STORE, .type = AIR_U64, .a = 0, .b = 3, .aux = 8},  /* 5: overwrites 4 */
      {.op = AIR_STORE, .type = AIR_U64, .a = 1, .b = 2, .aux = 8},  /* 6: partial overwrite only */
      {.op = AIR_STORE, .type = AIR_U64, .a = 1, .b = 3, .aux = 4},  /* 7: only low 4 bytes! */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0x1000},               /* 8 */
      {.op = AIR_CALL, .type = AIR_U64, .a = 8, .aux = 0},           /* 9: call barrier */
      {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8},           /* 10: reads A */
      {.op = AIR_LOAD, .type = AIR_U64, .a = 1, .aux = 8},           /* 11: reads B */
      {.op = AIR_ADD, .type = AIR_U64, .a = 10, .b = 11},            /* 12 */
    };
    AirCall call = {.nargs = 0};
    AirBlock bb = {.start = 0, .end = 13, .exit = AIR_RET, .result = 12};
    AirFunction f = {.v = v, .nv = 13, .vcap = 13, .block = &bb, .nb = 1, .bcap = 1,
                     .calls = &call, .ncalls = 1, .callcap = 1, .frame_size = 16};
    AirAaFacts facts = {0};
    assert(air_aa_facts_build(&f, &facts));
    unsigned fwd = 0;
    assert(air_aa_eliminate_redundant_loads(&f, &facts, &fwd));
    assert(f.v[4].op == AIR_NOP);   /* full overwrite eliminated */
    assert(f.v[5].op == AIR_STORE); /* live across call */
    assert(f.v[6].op == AIR_STORE); /* partial overwrite MUST survive */
    assert(f.v[7].op == AIR_STORE);
    air_aa_facts_dispose(&facts);
  }

  /* 3. Sparse cross-block constant private-frame RLE:
   *    diamond where both arms store 42 -> join load folds to AIR_IMM(42);
   *    negative control where arms store 42 vs 99 -> join load stays AIR_LOAD. */
  for (int same = 0; same < 2; same++) {
    AirValue v[] = {
      /* bb0: jnz arg0 -> bb2 else bb1 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},                    /* 0 */
      /* bb1: store 42 -> jmp bb3 */
      {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8},  /* 1 */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 42},                   /* 2 */
      {.op = AIR_STORE, .type = AIR_U64, .a = 1, .b = 2, .aux = 8},  /* 3 */
      /* bb2: store (same ? 42 : 99) -> next bb3 */
      {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8},  /* 4 */
      {.op = AIR_IMM, .type = AIR_U64, .imm = same ? 42u : 99u},     /* 5 */
      {.op = AIR_STORE, .type = AIR_U64, .a = 4, .b = 5, .aux = 8},  /* 6 */
      /* bb3: load [-8] -> ret */
      {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8},  /* 7 */
      {.op = AIR_LOAD, .type = AIR_U64, .a = 7, .aux = 8},           /* 8 */
    };
    AirBlock bbs[] = {
      {.start = 0, .end = 1, .exit = AIR_JNZ, .result = 0, .target = 2},
      {.start = 1, .end = 4, .exit = AIR_JMP, .target = 3},
      {.start = 4, .end = 7, .exit = AIR_NEXT},
      {.start = 7, .end = 9, .exit = AIR_RET, .result = 8},
    };
    AirFunction f = {.v = v, .nv = 9, .vcap = 9, .block = bbs, .nb = 4, .bcap = 4,
                     .frame_size = 16, .argc = 1};
    AirAaFacts facts = {0};
    assert(air_aa_facts_build(&f, &facts));
    unsigned fwd = 0;
    assert(air_aa_eliminate_redundant_loads(&f, &facts, &fwd));
    if (same) {
      assert(f.v[8].op == AIR_IMM && f.v[8].imm == 42u);
      /* Once the join load folded to AIR_IMM(42), private-frame DSE also
       * removes the now-unobserved stores in bb1 and bb2. */
      assert(f.v[3].op == AIR_NOP && f.v[6].op == AIR_NOP);
    } else {
      assert(f.v[8].op == AIR_LOAD);
    }
    air_aa_facts_dispose(&facts);
  }

  /* 4. #3 Cross-block VGET RLE (single-pred edge + join) + VSET clobber negative
   *    + #2 Cross-block bitset DSE (dead store before overwrite/exit). */
  for (int clobber_var = 0; clobber_var < 2; clobber_var++) {
    AirVar vars[1] = {{.type = AIR_U64, .uses = 1}};
    AirValue v[] = {
      /* bb0: slot[-8] = VGET(var0); jnz arg0 -> bb2 else bb1 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},                    /* 0 */
      {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8},  /* 1 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},                   /* 2 */
      {.op = AIR_STORE, .type = AIR_U64, .a = 1, .b = 2, .aux = 8},  /* 3 */
      /* bb1: optionally VSET(var0, 99); next bb2 */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 99},                   /* 4 */
      {.op = clobber_var ? AIR_VSET : AIR_NOP, .type = AIR_U64, .a = 4, .imm = 0}, /* 5 */
      /* bb2: load slot[-8] -> ret */
      {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8},  /* 6 */
      {.op = AIR_LOAD, .type = AIR_U64, .a = 6, .aux = 8},           /* 7 */
    };
    AirBlock bbs[] = {
      {.start = 0, .end = 4, .exit = AIR_JNZ, .result = 0, .target = 2},
      {.start = 4, .end = 6, .exit = AIR_NEXT},
      {.start = 6, .end = 8, .exit = AIR_RET, .result = 7},
    };
    AirFunction f = {.v = v, .nv = 8, .vcap = 8, .block = bbs, .nb = 3, .bcap = 3,
                     .vars = vars, .nvars = 1, .varcap = 1,
                     .frame_size = 16, .argc = 1, .cir_frame_private = 1};
    AirAaFacts facts = {0};
    assert(air_aa_facts_build(&f, &facts));
    assert(facts.frame_no_escape == 1);
    unsigned fwd = 0;
    assert(air_aa_eliminate_redundant_loads(&f, &facts, &fwd));
    if (!clobber_var) {
      /* Join load replaced by AIR_VGET(0), and dead store v[3] swept by #2 bitset DSE! */
      assert(f.v[7].op == AIR_VGET && f.v[7].imm == 0);
      assert(f.v[3].op == AIR_NOP);
    } else {
      /* VSET(0) on arm bb1 kills VGET(0) reaching bb2: load & store must survive! */
      assert(f.v[7].op == AIR_LOAD);
      assert(f.v[3].op == AIR_STORE);
    }
    air_aa_facts_dispose(&facts);
  }

  /* 5. #5 Cheap Sparse MemorySSA: cross-block load through clean restrict ptr
   *    across a disjoint store to a second restrict ptr in an intervening block,
   *    plus non-restrict aliasing negative control. */
  for (int use_restrict = 0; use_restrict < 2; use_restrict++) {
    uint8_t prestrict[2] = {(uint8_t)use_restrict, (uint8_t)use_restrict};
    AirValue v[] = {
      /* bb0: *p = 777; next bb1 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},                    /* 0: p */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 777},                  /* 1 */
      {.op = AIR_STORE, .type = AIR_U64, .a = 0, .b = 1, .aux = 8},  /* 2: *p = 777 */
      /* bb1: *q = 888; next bb2 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},                    /* 3: q */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 888},                  /* 4 */
      {.op = AIR_STORE, .type = AIR_U64, .a = 3, .b = 4, .aux = 8},  /* 5: *q = 888 */
      /* bb2: return *p */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},                    /* 6: p */
      {.op = AIR_LOAD, .type = AIR_U64, .a = 6, .aux = 8},           /* 7: *p */
    };
    AirBlock bbs[] = {
      {.start = 0, .end = 3, .exit = AIR_NEXT},
      {.start = 3, .end = 6, .exit = AIR_NEXT},
      {.start = 6, .end = 8, .exit = AIR_RET, .result = 7},
    };
    AirFunction f = {.v = v, .nv = 8, .vcap = 8, .block = bbs, .nb = 3, .bcap = 3,
                     .param_restrict = prestrict, .argc = 2, .use_cfg_analysis = 1};
    AirAaFacts facts = {0};
    assert(air_aa_facts_build(&f, &facts));
    unsigned fwd = 0;
    assert(air_aa_eliminate_redundant_loads(&f, &facts, &fwd));
    if (use_restrict) {
      assert(fwd >= 1 && f.v[7].op == AIR_IMM && f.v[7].imm == 777u);
    } else {
      assert(f.v[7].op == AIR_LOAD);
    }
    air_aa_facts_dispose(&facts);
  }
}


/* Store metadata names an address/result, not necessarily the vector width.
 * Cover the uppermost bytes: treating a YMM/ZMM store as 16B would let an
 * earlier read of the final lane survive a possibly overwriting store. */
static void vector_load_residency(void) {
  for (unsigned w=16;w<=64;w*=2) for (unsigned mode=0;mode<5;mode++) {
    unsigned src=0, dst=1;
    AirValue v[]={
      {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-128},
      {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)(-128+(int)w-16)},
      {.op=AIR_V128_LOAD,.type=AIR_SVEC,.vec_bytes=w,.a=src},
      {.op=AIR_V128_LOAD,.type=AIR_SVEC,.vec_bytes=16,.a=dst},
      {.op=AIR_NOP,.type=AIR_U64},
      {.op=AIR_V128_LOAD,.type=AIR_SVEC,.vec_bytes=16,.a=dst},
      {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64},
      {.op=AIR_V128_STORE,.type=AIR_U64,.a=6,.b=5},
      {.op=AIR_IMM,.type=AIR_U64}
    };
    if(mode==1)v[4]=(AirValue){.op=AIR_V128_STORE,.type=AIR_U64,.a=src,.b=2};
    if(mode==2)v[5].aux=AIR_VEC_MEM_ALIGNED;
    if(mode==3)v[4]=(AirValue){.op=AIR_X64_PAUSE,.type=AIR_U64};
    if(mode==4&&w>16)v[5].vec_bytes=w;
    AirBlock b={.end=9,.exit=AIR_RET,.result=8};
    AirFunction f={.v=v,.nv=9,.block=&b,.nb=1,.frame_size=128,.x64_opt_flags=AIR_X64_OPT_VECTOR_AA};
    AirAaFacts facts={0};unsigned forwarded=0;
    assert(air_aa_facts_build(&f,&facts));
    if(mode==1){
      AirAaAccess reads[3], wr;unsigned n=0;int written=0;
      assert(air_aa_wide_op_accesses(&facts,&f,4,reads,&n,&wr,&written));
      assert(written && wr.width==w);
    }
    assert(air_aa_eliminate_redundant_loads(&f,&facts,&forwarded));
    assert((f.v[5].op==AIR_NOP)==(mode==0||(mode==4&&w==16)));
    air_aa_facts_dispose(&facts);
  }
}
int main(void) {
  vector_load_residency();
  test_c_scalar_classes();
  test_v128_explicit_ranges();
  test_v128_schedule();
  test_wide_op_aa_and_dse();
  test_memcpy_equation_transport();
  test_readonly_callee_rle();
  test_frame_readonly_callee_rle();
  test_rse_dse_and_cross_block_const_rle();
  test_memory_contract();
  test_overlap();
  test_equal();
  test_contains();
  test_may_alias();
  test_frame_range();
  test_derive_use();
  test_escape_operands();
  test_call_effects();
  test_facts_disjoint();
  test_facts_escape();
  test_facts_unknown();
  test_facts_sub_imm_pointer();
  test_home_overlap_revokes();
  test_load_elimination();
  test_sched_uses_facts();
  test_sched_renumbered_alias_facts();
  test_private_dse_read_boundary();
  test_restrict_subtract_limits();
  test_frame_no_escape();
  puts("air_aa: ok");
  return 0;
}
