/* Compile normally and with the observer. The callback sees the FINAL bytes;
 * the test compares even the resolved rel32 displacement byte-for-byte. */
#include "air/tier.h"
#include "air/x64_observe.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                     \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)
typedef struct {
  uint8_t bytes[1024];
  size_t size;
  unsigned calls;
} Result;
static void capture(void *ctx, const AirFunction *f, const AirAllocation *a,
                    int32_t vb, const unsigned *starts, const unsigned *terms,
                    const uint8_t *bytes, size_t size) {
  Result *r = ctx;
  (void)vb;
  CHECK(f->nb == 3 && f->block[0].exit == AIR_JNZ && a &&
        size <= sizeof r->bytes);
  CHECK(starts[0] <= terms[0] && terms[0] < starts[1] && starts[2] < size &&
        starts[1] >= 6);
  unsigned pc = starts[1] - 6;
  CHECK(bytes[pc] == 0x0f && (bytes[pc + 1] & 0xf0) == 0x80);
  int32_t rel;
  memcpy(&rel, bytes + pc + 2, 4);
  CHECK((int64_t)starts[1] + rel == starts[f->block[0].target]);
  memcpy(r->bytes, bytes, size);
  r->size = size;
  ++r->calls;
}
int main(void) {
  AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_I64},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 19},
      {.op = AIR_ICMP, .type = AIR_BOOL, .a = 0, .b = 1, .aux = AIR_CC_EQ},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 7},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 11}};
  AirBlock b[] = {
      {.start = 0, .end = 3, .exit = AIR_JNZ, .result = 2, .target = 2},
      {.start = 3, .end = 4, .exit = AIR_RET, .result = 3},
      {.start = 4, .end = 5, .exit = AIR_RET, .result = 4}};
  uint8_t param = 0;
  AirFunction f = {.v = v,
                   .nv = 5,
                   .vcap = 5,
                   .block = b,
                   .nb = 3,
                   .bcap = 3,
                   .param_f64 = &param,
                   .argc = 1,
                   .param_cap = 1};
  AirMachineCode ref = {0}, seen = {0};
  AirFunction owned = {0};
  Result result = {0};
  CHECK(air_compile_copy(AIR_TARGET_X64_SYSV, &f, &ref));
  CHECK(air_function_clone(&f, &owned));
  CHECK(air_compile_x64_observed(AIR_TARGET_X64_SYSV, &owned, &seen, NULL, NULL,
                                 capture, &result));
  CHECK(!owned.x64_opt_stats && result.calls == 1 && seen.size == result.size &&
        seen.size == ref.size);
  CHECK(!memcmp(seen.bytes, ref.bytes, ref.size) &&
        !memcmp(ref.bytes, result.bytes, ref.size));
  air_machine_code_dispose(&seen);
  air_machine_code_dispose(&ref);
  air_function_free(&owned);
  puts("observed allocation, fused Jcc, target and bytes match baseline");
  return 0;
}
