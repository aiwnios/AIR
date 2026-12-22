/* Win64 inline __chkstk 4 KiB stack-guard probe regression test.
 * Verifies that Win64 frames >= 4096 bytes emit the 4 KiB probe loop,
 * preserve pinned/incoming registers, and execute cleanly across boundary
 * frame sizes, while SysV and small Win64 frames omit the probe. */
#undef NDEBUG
#include "air/air.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

static int has_bytes(const uint8_t *hay, size_t hay_len,
                     const uint8_t *needle, size_t needle_len) {
  if (needle_len > hay_len) return 0;
  for (size_t i = 0; i + needle_len <= hay_len; i++) {
    if (memcmp(hay + i, needle, needle_len) == 0) return 1;
  }
  return 0;
}

static void run_case(AirTarget abi, uint32_t frame_size, int expect_loop,
                     int expect_probe) {
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = 1},
  };
  AirBlock block = {.end = 3, .exit = AIR_RET, .result = 2};
  uint8_t abi_arg[2] = {0, 0};
  AirFunction f = {
    .v = v, .nv = 3, .vcap = 3,
    .block = &block, .nb = 1, .bcap = 1,
    .argc = 2, .param_cap = 2, .param_f64 = abi_arg,
    .frame_size = frame_size,
  };
  AirMachineCode code = {0};
  assert(air_compile_copy(abi, &f, &code));

  static const uint8_t loop_pat[] = {
    0x48, 0x81, 0xec, 0x00, 0x10, 0x00, 0x00, /* sub rsp, 4096 */
    0x85, 0x04, 0x24,                         /* test [rsp], eax */
  };
  static const uint8_t probe_pat[] = {
    0x85, 0x04, 0x24,                         /* test [rsp], eax */
  };
  assert(has_bytes(code.bytes, code.size, loop_pat, sizeof loop_pat) == expect_loop);
  assert(has_bytes(code.bytes, code.size, probe_pat, sizeof probe_pat) == expect_probe);

  void *mem = mmap(NULL, code.size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  memcpy(mem, code.bytes, code.size);
  assert(mprotect(mem, code.size, PROT_READ | PROT_EXEC) == 0);

  uint64_t (*fn_sysv)(uint64_t, uint64_t) = mem;
  uint64_t (__attribute__((ms_abi)) *volatile fn_win64)(uint64_t, uint64_t) = mem;
  uint64_t a = UINT64_C(0x1122334455667788);
  uint64_t b = UINT64_C(0x0102030405060708);
  uint64_t got = (abi == AIR_TARGET_X64_WIN64) ? fn_win64(a, b) : fn_sysv(a, b);
  assert(got == a + b);

  assert(munmap(mem, code.size) == 0);
  air_machine_code_dispose(&code);
}

int main(void) {
  /* Small frames never probe. */
  run_case(AIR_TARGET_X64_WIN64, 1024, 0, 0);
  run_case(AIR_TARGET_X64_WIN64, 4000, 0, 0);
  /* Boundary around 4096 bytes (h_neg adds 16 bytes -> frame_sub == 4096 at
   * frame_size == 4080, single probe; >= 4096 enters the 4 KiB loop). */
  run_case(AIR_TARGET_X64_WIN64, 4080, 0, 1);
  run_case(AIR_TARGET_X64_WIN64, 4096, 1, 1);
  run_case(AIR_TARGET_X64_WIN64, 16544, 1, 1);
  run_case(AIR_TARGET_X64_WIN64, 32768, 1, 1);
  /* SysV never emits Win64 stack probes. */
  run_case(AIR_TARGET_X64_SYSV, 16544, 0, 0);
  return 0;
}
