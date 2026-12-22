/* s390x target-lowering rules: generated decisions, backend hooks and the
 * instructions the selector actually emits. */
#undef NDEBUG
/* The bootstrap variant runs this same oracle against the checked-in
 * AIRRules snapshot instead of the build-tree generated C. */
#if defined(AIR_FORCE_BOOTSTRAP_RULES) && AIR_FORCE_BOOTSTRAP_RULES
#undef AIR_USE_GENERATED_REWRITE_RULES
#endif
#include <assert.h>
#include <string.h>
#include "air/air.h"
#include "air/s390x_layout.h"

static AirMachineCode compile_s390x(AirValue *v, unsigned nv) {
  AirBlock b = {.end = nv, .exit = AIR_RET, .result = nv - 1};
  uint8_t param_f64[8] = {0};
  AirFunction f = {.v = v, .nv = nv, .vcap = nv, .block = &b, .nb = 1,
                   .bcap = 1, .argc = 1, .param_f64 = param_f64};
  assert(air_valid(&f));
  AirMachineCode mc = {0};
  assert(air_compile_copy(AIR_TARGET_S390X, &f, &mc) && mc.size);
  return mc;
}

static void shorter_than(AirValue *selected, AirValue *fallback) {
  AirMachineCode good = compile_s390x(selected, 3);
  AirMachineCode plain = compile_s390x(fallback, 3);
  assert(good.size < plain.size);
  air_machine_code_dispose(&good);
  air_machine_code_dispose(&plain);
}

int main(void) {
  assert(air_s390x_target_s390x_shift_imm(3));
  assert(!air_s390x_target_s390x_shift_imm(64));
  assert(air_s390x_target_s390x_add_imm16((uint64_t)-32768));
  assert(!air_s390x_target_s390x_add_imm16(32768));
  assert(air_s390x_target_s390x_add_imm32((uint64_t)INT32_MAX));
  assert(!air_s390x_target_s390x_add_imm32((uint64_t)INT32_MAX + 1));
  assert(air_s390x_target_s390x_address_disp20((uint64_t)-524288));
  assert(!air_s390x_target_s390x_address_disp20(524288));

  assert(risc_s390x_add_imm16(5) && !risc_s390x_add_imm16(0x10000));
  assert(risc_s390x_add_imm32(0x10000) && !risc_s390x_add_imm32(INT64_C(1) << 32));
  /* LAY carries a signed 20-bit displacement: -524288..524287. */
  assert(risc_s390x_disp20(-524288) && !risc_s390x_disp20(INT64_C(1) << 20));

  {
    AirValue good[] = {{.op=AIR_ARG,.type=AIR_U64},
                       {.op=AIR_IMM,.type=AIR_U64,.imm=0x10000},
                       {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1}};
    AirValue bad[] = {{.op=AIR_ARG,.type=AIR_U64},
                      {.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_C(0x80000000)},
                      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1}};
    shorter_than(good, bad); /* agfi versus materialize + agr */
  }
  {
    AirValue good[] = {{.op=AIR_ARG,.type=AIR_U64},
                       {.op=AIR_IMM,.type=AIR_U64,.imm=0x100000},
                       {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1}};
    AirValue bad[] = {{.op=AIR_ARG,.type=AIR_U64},
                      {.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_C(0x800000000)},
                      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1}};
    shorter_than(good, bad); /* lay versus materialize + agr */
  }
  return 0;
}
