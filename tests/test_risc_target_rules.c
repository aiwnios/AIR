/* Target-lowering rules for the shared AArch64/RV64 backend: generated
 * decisions, backend hooks and the instructions actually selected. */
#undef NDEBUG
/* The bootstrap variant runs this same oracle against the checked-in
 * AIRRules snapshot instead of the build-tree generated C. */
#if defined(AIR_FORCE_BOOTSTRAP_RULES) && AIR_FORCE_BOOTSTRAP_RULES
#undef AIR_USE_GENERATED_REWRITE_RULES
#endif
#include <assert.h>
#include <string.h>
#include "air/air.h"
#include "air/risc64_layout.h"

static AirMachineCode compile_target(AirTarget target, AirValue *v, unsigned nv,
                                     unsigned argc) {
  AirBlock b = {.end = nv, .exit = AIR_RET, .result = nv - 1};
  uint8_t param_f64[8] = {0};
  AirFunction f = {.v = v, .nv = nv, .vcap = nv, .block = &b, .nb = 1,
                   .bcap = 1, .argc = argc, .param_f64 = param_f64};
  assert(air_valid(&f));
  AirMachineCode mc = {0};
  assert(air_compile_copy(target, &f, &mc) && mc.size);
  return mc;
}

/* Little-endian instruction word, independent of host byte order. */
static uint32_t word_at(const AirMachineCode *mc, unsigned index) {
  unsigned at = index * 4;
  assert(at + 4 <= mc->size);
  return (uint32_t)mc->bytes[at] | (uint32_t)mc->bytes[at + 1] << 8 |
         (uint32_t)mc->bytes[at + 2] << 16 | (uint32_t)mc->bytes[at + 3] << 24;
}

static int has_word(const AirMachineCode *mc, uint32_t mask, uint32_t expect) {
  for (unsigned i = 0; i + 4 <= mc->size; i += 4)
    if ((word_at(mc, i / 4) & mask) == expect) return 1;
  return 0;
}

static void shorter_than(const char *what, AirTarget target,
                         AirValue *selected, unsigned ns,
                         AirValue *fallback, unsigned nf, unsigned argc) {
  AirMachineCode good = compile_target(target, selected, ns, argc);
  AirMachineCode plain = compile_target(target, fallback, nf, argc);
  assert(good.size < plain.size);
  (void)what;
  air_machine_code_dispose(&good);
  air_machine_code_dispose(&plain);
}

int main(void) {
  /* AArch64 decisions and their negatives. */
  assert(air_a64_target_a64_shift_imm(3));
  assert(!air_a64_target_a64_shift_imm(64));
  assert(air_a64_target_a64_add_sub_imm(5));
  assert(air_a64_target_a64_add_sub_imm(0x123000));
  assert(!air_a64_target_a64_add_sub_imm(0x1234));
  assert(air_a64_target_a64_logic_imm(0xff));
  assert(!air_a64_target_a64_logic_imm(0));
  assert(air_a64_target_a64_test_bit(UINT64_C(1) << 5));
  assert(!air_a64_target_a64_test_bit(3));
  assert(air_a64_target_a64_cmp_imm(9));
  assert(!air_a64_target_a64_cmp_imm(0x1234));

  /* RV64 decisions and their negatives. */
  assert(air_rv64_target_rv64_shift_imm(3));
  assert(!air_rv64_target_rv64_shift_imm(64));
  assert(air_rv64_target_rv64_andi_mask(0xff));
  assert(!air_rv64_target_rv64_andi_mask(0x1234));
  assert(air_rv64_target_rv64_addi_offset((uint64_t)-2048));
  assert(!air_rv64_target_rv64_addi_offset(2048));
  assert(air_rv64_target_rv64_mul_short(5));
  assert(!air_rv64_target_rv64_mul_short(6));

  /* E2K decisions; the E2K backend itself is an opt-in build. */
  assert(air_e2k_target_e2k_commute_immediate(32));
  assert(!air_e2k_target_e2k_commute_immediate(31));
  assert(air_e2k_target_e2k_invert_compare(32));
  assert(!air_e2k_target_e2k_invert_compare(31));
  assert(air_e2k_target_e2k_strength_reduce_power(8));
  assert(!air_e2k_target_e2k_strength_reduce_power(0) && !air_e2k_target_e2k_strength_reduce_power(6));

  /* Backend hooks compose the generated decision with the encodability. */
  assert(risc_a64_test_bit(4) && !risc_a64_test_bit(0));
  assert(risc_a64_cmp_imm(0x123000) && !risc_a64_cmp_imm(0x1234));
  assert(risc_rv64_andi_mask(0xff) && !risc_rv64_andi_mask(0x1234));

  /* RV64: shift immediate, ANDI and ADDI are shorter than materializing. */
  {
    AirValue shift[] = {{.op=AIR_ARG,.type=AIR_U64},
                        {.op=AIR_IMM,.type=AIR_U64,.imm=3},
                        {.op=AIR_SHL,.type=AIR_U64,.a=0,.b=1}};
    AirMachineCode mc = compile_target(AIR_TARGET_RV64, shift, 3, 1);
    assert(has_word(&mc, 0x707fu, 0x1013u)); /* slli */
    air_machine_code_dispose(&mc);
  }
  {
    AirValue good[] = {{.op=AIR_ARG,.type=AIR_U64},
                       {.op=AIR_IMM,.type=AIR_U64,.imm=0xff},
                       {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1}};
    AirValue bad[] = {{.op=AIR_ARG,.type=AIR_U64},
                      {.op=AIR_IMM,.type=AIR_U64,.imm=0x1234},
                      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1}};
    shorter_than("rv64 andi", AIR_TARGET_RV64, good, 3, bad, 3, 1);
  }
  {
    AirValue good[] = {{.op=AIR_ARG,.type=AIR_U64},
                       {.op=AIR_IMM,.type=AIR_U64,.imm=5},
                       {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1}};
    AirValue bad[] = {{.op=AIR_ARG,.type=AIR_U64},
                      {.op=AIR_IMM,.type=AIR_U64,.imm=5000},
                      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1}};
    shorter_than("rv64 addi", AIR_TARGET_RV64, good, 3, bad, 3, 1);
  }

  /* AArch64: imm12 ADD, bitmask AND and imm12 CMP are shorter. */
  {
    AirValue good[] = {{.op=AIR_ARG,.type=AIR_U64},
                       {.op=AIR_IMM,.type=AIR_U64,.imm=5},
                       {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1}};
    AirValue bad[] = {{.op=AIR_ARG,.type=AIR_U64},
                      {.op=AIR_IMM,.type=AIR_U64,.imm=0x1234},
                      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1}};
    shorter_than("a64 add imm12", AIR_TARGET_AARCH64, good, 3, bad, 3, 1);
  }
  {
    AirValue good[] = {{.op=AIR_ARG,.type=AIR_U64},
                       {.op=AIR_IMM,.type=AIR_U64,.imm=0xff},
                       {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1}};
    AirValue bad[] = {{.op=AIR_ARG,.type=AIR_U64},
                      {.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_C(0x123456789)},
                      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1}};
    shorter_than("a64 and bitmask", AIR_TARGET_AARCH64, good, 3, bad, 3, 1);
  }
  {
    AirValue good[] = {{.op=AIR_ARG,.type=AIR_U64},
                       {.op=AIR_IMM,.type=AIR_U64,.imm=9},
                       {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_EQ}};
    AirValue bad[] = {{.op=AIR_ARG,.type=AIR_U64},
                      {.op=AIR_IMM,.type=AIR_U64,.imm=0x1234},
                      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_EQ}};
    shorter_than("a64 cmp imm12", AIR_TARGET_AARCH64, good, 3, bad, 3, 1);
  }
  return 0;
}
