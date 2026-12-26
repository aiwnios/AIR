/* Target-lowering rules: the generated semantic decisions, the backend cost
 * hooks, and the bytes the x64 selector actually emits. */
#undef NDEBUG
/* The bootstrap variant runs this same oracle against the checked-in
 * AIRRules snapshot instead of the build-tree generated C. */
#if defined(AIR_FORCE_BOOTSTRAP_RULES) && AIR_FORCE_BOOTSTRAP_RULES
#undef AIR_USE_GENERATED_REWRITE_RULES
#endif
#include <assert.h>
#include <string.h>
#include "air/air.h"
#include "air/block_ir.h"
#include "air/x64_layout.h"

static unsigned count_byte(const AirMachineCode *mc, unsigned char byte) {
  unsigned count = 0;
  for (size_t i = 0; i < mc->size; i++) count += mc->bytes[i] == byte;
  return count;
}

static AirMachineCode compile_one(AirValue *v, unsigned nv, unsigned argc) {
  AirBlock b = {.end = nv, .exit = AIR_RET, .result = nv - 1};
  uint8_t param_f64[8] = {0};
  AirFunction f = {.v = v, .nv = nv, .vcap = nv, .block = &b, .nb = 1,
                   .bcap = 1, .argc = argc, .param_f64 = param_f64};
  assert(air_valid(&f));
  AirMachineCode mc = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, &f, &mc) && mc.size);
  return mc;
}

static void test_adjacent_wide_store_literals(void) {
  /* Distinct value IDs can share the same reserved literal register across
   * consecutive stores, but changing the bits must materialize them. */
  static const uint8_t bytes[] = {0xef,0xcd,0xab,0x90,0x78,0x56,0x34,0x12};
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_C(0x1234567890abcdef)},
    {.op=AIR_STORE,.type=AIR_I64,.a=0,.b=1,.aux=8},
    {.op=AIR_IMM,.type=AIR_U64,.imm=8},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=3},
    {.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_C(0x1234567890abcdef)},
    {.op=AIR_STORE,.type=AIR_I64,.a=4,.b=5,.aux=8},
    {.op=AIR_IMM,.type=AIR_U64}
  };
  for (int different=0; different<2; different++) {
    if (different) v[5].imm ^= UINT64_C(1);
    AirMachineCode mc = compile_one(v, 8, 1);
    unsigned first=0, changed=0;
    for (size_t i=0; i+sizeof bytes<=mc.size; i++) {
      first += !memcmp(mc.bytes+i,bytes,sizeof bytes);
      changed += mc.bytes[i]==(bytes[0]^1) &&
                 !memcmp(mc.bytes+i+1,bytes+1,sizeof bytes-1);
    }
    assert(first==1 && changed==(unsigned)different);
    air_machine_code_dispose(&mc);
  }
}

static void test_zero_vector_fill(void) {
  /* SSE2 uses one register-zeroing instruction. Exactly 16 bytes never
   * materialize a GPR zero; one scalar tail byte still needs the GPR. */
  static const uint8_t vector_only[] = {0x66,0x0f,0xef,0xc0, 0xf3,0x0f,0x7f,0x07};
  static const uint8_t with_tail[] = {
    0x45,0x31,0xd2, 0x66,0x0f,0xef,0xc0, 0xf3,0x0f,0x7f,0x07, 0x44,0x88,0x57,0x10
  };
  uint8_t bytes[128];
  X64Stream stream = {.bytes=bytes,.cap=sizeof bytes};
  x64_memset_small(&stream, 7, 10, 0, 16, 0, 1);
  assert(!stream.failed && stream.len==sizeof vector_only &&
         !memcmp(bytes,vector_only,sizeof vector_only));
  stream.len=0;
  x64_memset_small(&stream, 7, 10, 0, 17, 0, 1);
  assert(!stream.failed && stream.len==sizeof with_tail &&
         !memcmp(bytes,with_tail,sizeof with_tail));
}

static void test_ones_vector_fill(void) {
  static const uint8_t vector_only[] = {0x66,0x0f,0x76,0xc0, 0xf3,0x0f,0x7f,0x07};
  static const uint8_t with_tail[] = {
    0x49,0xc7,0xc2,0xff,0xff,0xff,0xff, 0x66,0x0f,0x76,0xc0,
    0xf3,0x0f,0x7f,0x07, 0x44,0x88,0x57,0x10
  };
  uint8_t bytes[128];
  X64Stream stream = {.bytes=bytes,.cap=sizeof bytes};
  x64_memset_small(&stream, 7, 10, 0, 16, 0xff, 1);
  assert(!stream.failed && stream.len==sizeof vector_only &&
         !memcmp(bytes,vector_only,sizeof vector_only));
  stream.len=0;
  x64_memset_small(&stream, 7, 10, 0, 17, 0xff, 1);
  assert(!stream.failed && stream.len==sizeof with_tail &&
         !memcmp(bytes,with_tail,sizeof with_tail));
}

int main(void) {
  test_zero_vector_fill();
  test_ones_vector_fill();
  test_adjacent_wide_store_literals();
  /* 1. LEA displacement: ADD x, imm32 is selected only for a real disp32
   *    and only when the destination is free (the backend cost hook). */
  assert(air_x64_target_x64_add_imm_lea(5));
  assert(air_x64_target_x64_add_imm_lea((uint64_t)INT32_MAX));
  assert(!air_x64_target_x64_add_imm_lea(0));
  assert(!air_x64_target_x64_add_imm_lea((uint64_t)INT32_MAX + 1));
  assert(x64_cost_lea_displacement(1, 0));
  assert(!x64_cost_lea_displacement(0, 0));

  /* 2. SUB x, imm32 has no positive disp32 for INT32_MIN. */
  assert(air_x64_target_x64_sub_imm_lea(1));
  assert(!air_x64_target_x64_sub_imm_lea(0));
  assert(!air_x64_target_x64_sub_imm_lea((uint64_t)INT32_MIN));

  /* 3. Register ADD: word widths only, and SIB cannot index rsp/r12. */
  assert(air_x64_target_x64_add_reg_lea(32));
  assert(air_x64_target_x64_add_reg_lea(64));
  assert(!air_x64_target_x64_add_reg_lea(16));
  assert(x64_cost_lea_sum(2, 0, 1));
  assert(!x64_cost_lea_sum(0, 0, 1));
  assert(!x64_cost_lea_sum(2, 0, 4));

  /* 4. CMP x, 0 becomes TEST x, x. */
  assert(air_x64_target_x64_cmp_zero_test(0));
  assert(!air_x64_target_x64_cmp_zero_test(1));

  /* 5. Store-immediate selection keeps the exact width/encoding contract. */
  assert(air_x64_target_x64_store_immediate(1, 0));
  assert(air_x64_target_x64_store_immediate(2, 0));
  assert(air_x64_target_x64_store_immediate(4, 0xffffffffu));
  assert(air_x64_target_x64_store_immediate(8, (uint64_t)(int64_t)-1));
  assert(!air_x64_target_x64_store_immediate(4, 0));
  assert(!air_x64_target_x64_store_immediate(8, UINT64_C(0x80000000)));
  assert(!air_x64_target_x64_store_immediate(8, 0));

  /* Emitted selection: a live source forces LEA for the first add, while
   * the single-use form keeps the destructive ADD. */
  {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=5},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=0}
    };
    AirMachineCode mc = compile_one(v, 4, 1);
    assert(count_byte(&mc, 0x8d) >= 1); /* LEA */
    air_machine_code_dispose(&mc);
  }
  {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=5},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1}
    };
    AirMachineCode mc = compile_one(v, 3, 1);
    /* At a return the destination is RAX: LEA fuses the add and move. */
    const uint8_t terminal[] = {0x48,0x8d,0x47,5,0xc3};
    assert(mc.size == sizeof terminal && !memcmp(mc.bytes,terminal,sizeof terminal));
    air_machine_code_dispose(&mc);
  }
  {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=5},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=2},
      {.op=AIR_STORE,.type=AIR_U64,.a=1,.b=3,.aux=8},
      {.op=AIR_IMM,.type=AIR_U64}
    };
    AirMachineCode mc = compile_one(v, 6, 2);
    assert(count_byte(&mc,0x8d)==0 && count_byte(&mc,0x83)>=1); /* destructive ADD */
    air_machine_code_dispose(&mc);
  }
  /* Register ADD with two live sources uses one LEA instead of MOV+ADD. */
  {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=0},
      {.op=AIR_ADD,.type=AIR_U64,.a=3,.b=1}
    };
    AirMachineCode mc = compile_one(v, 5, 2);
    assert(count_byte(&mc, 0x8d) >= 1);
    air_machine_code_dispose(&mc);
  }
  /* Zero compare selects TEST (0x85); a nonzero compare selects CMP. */
  {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0},
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_EQ}
    };
    AirMachineCode mc = compile_one(v, 3, 1);
    assert(count_byte(&mc, 0x85) >= 1);
    air_machine_code_dispose(&mc);
  }
  {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_EQ}
    };
    AirMachineCode mc = compile_one(v, 3, 1);
    assert(count_byte(&mc, 0x85) == 0);
    air_machine_code_dispose(&mc);
  }
  /* Exact single-chunk copies have no pointer-direction check. Two scalar
   * chunks without SSE2 still need the old check to handle overlap. */
  {
    static const uint8_t word[] = {0x4c,0x8b,0x16, 0x4c,0x89,0x17};
    static const uint8_t vector[] = {0xf3,0x0f,0x6f,0x06, 0xf3,0x0f,0x7f,0x07};
    static const uint8_t direction[] = {0x48,0x39,0xf7};
    /* 32 bytes with SSE2: two overlapping snapshot chunks, all loads before
     * both stores, so no direction check is needed. */
    static const uint8_t snapshot32[] = {
      0xf3,0x0f,0x6f,0x46,0x10, 0xf3,0x0f,0x6f,0x0e,
      0xf3,0x0f,0x7f,0x0f, 0xf3,0x0f,0x7f,0x47,0x10};
    uint8_t bytes[128];
    X64Stream stream = {.bytes=bytes,.cap=sizeof bytes};
    x64_memcpy_small(&stream, 7, 6, 10, 0, 1, 8, 0);
    assert(!stream.failed && stream.len==sizeof word && !memcmp(bytes,word,sizeof word));
    stream.len=0;
    x64_memcpy_small(&stream, 7, 6, 10, 0, 1, 16, 1);
    assert(!stream.failed && stream.len==sizeof vector && !memcmp(bytes,vector,sizeof vector));
    stream.len=0;
    x64_memcpy_small(&stream, 7, 6, 10, 0, 1, 16, 0);
    assert(!stream.failed && stream.len>sizeof direction &&
           !memcmp(bytes,direction,sizeof direction));
    stream.len=0;
    x64_memcpy_small(&stream, 7, 6, 10, 0, 1, 32, 1);
    assert(!stream.failed && stream.len==sizeof snapshot32 &&
           !memcmp(bytes,snapshot32,sizeof snapshot32));
  }

  return 0;
}
