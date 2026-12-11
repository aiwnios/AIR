/* A distant use of a stable VGET must have the same call/loop code as an
 * adjacent use. Reassigning the slot, however, must preserve the snapshot. */
#undef NDEBUG
#include "air/air.h"
#include "air/text.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

static AirMachineCode compile(AirTarget abi, unsigned gap, int overwrite) {
  char text[8192];
  char *p = text;
  p += sprintf(p, "air 3\nfn f u64 u64 u64\n");
  /* More slots than nonvolatile registers enables loop-weighted homes on
   * both ABIs; the only active homes are value, callback and result. */
  for (int i = 0; i < 8; i++) p += sprintf(p, "slot u64\n");
  p += sprintf(p, "call 0 0 0 0 0 0 0 -1 0 0\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
    "2 = vset u64 0 0 0 0 0\n3 = vset u64 1 0 0 0 1\nnext\nblock 1\n"
    "4 = vget u64 0 0 0 0 0\n5 = vget u64 0 0 0 0 1\n"
    "6 = call u64 5 0 0 0 0\n");
  unsigned i = 7;
  for (unsigned j = 0; j < gap; j++) p += sprintf(p, "%u = nop u64 0 0 0 0 0\n", i++);
  if (overwrite) p += sprintf(p, "%u = vset u64 6 0 0 0 0\n", i++);
  /* if (!(old + callback())) repeat, then return (old + callback()) ^ current. */
  unsigned sum = i++;
  p += sprintf(p, "%u = add u64 4 6 0 0 0\n%u = vset u64 %u 0 0 0 2\n",
               sum, i++, sum);
  unsigned cond = i++;
  p += sprintf(p, "%u = zero u64 %u 0 0 0 0\njnz %u 1\nblock 2\n", cond, sum, cond);
  unsigned cur = i++, saved = i++;
  p += sprintf(p, "%u = vget u64 0 0 0 0 0\n%u = vget u64 0 0 0 0 2\n"
               "%u = xor u64 %u %u 0 0 0\nret %u\n", cur, saved, i, cur, saved, i);
  AirTextProgram *program = air_text_parse(text, p - text, NULL);
  AirMachineCode code = {0};
  assert(program && air_compile(abi, air_text_function(program), &code));
  air_text_free(program);
  return code;
}

static uint64_t replies[2];
static unsigned calls;
static uint64_t callback(void) { assert(calls < 2); return replies[calls++]; }
static uint64_t __attribute__((ms_abi)) callback_ms(void) { return callback(); }

int main(void) {
  for (int abi = AIR_TARGET_X64_SYSV; abi <= AIR_TARGET_X64_WIN64; abi++) {
    for (int overwrite = 0; overwrite <= 1; overwrite++) {
      AirMachineCode short_code = compile(abi, 0, overwrite);
      /* Exercise the bounded forward scan and the reverse scan, including
       * the exact 32-record block threshold in either overwrite variant. */
      static const unsigned gaps[] = {14, 23, 24, 25, 26, 35, 65};
      for (unsigned j = 0; j < sizeof gaps / sizeof gaps[0]; j++) {
        AirMachineCode code = compile(abi, gaps[j], overwrite);
        assert(code.size == short_code.size && !memcmp(code.bytes, short_code.bytes, code.size));
        void *mem = mmap(NULL, code.size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
        assert(mem != MAP_FAILED);
        memcpy(mem, code.bytes, code.size);
        assert(mprotect(mem, code.size, PROT_READ|PROT_EXEC) == 0);
        uint64_t (*fn)(uint64_t, uintptr_t) = mem;
        uint64_t (__attribute__((ms_abi)) *volatile ms)(uint64_t, uintptr_t) = mem;
        for (uint64_t n = 1; n <= 256; n++) {
          uint64_t x = n * UINT64_C(0xe7037ed1a0b428db);
          int repeat = n & 1;
          replies[0] = repeat ? -x : x;
          replies[1] = 0;
          calls = 0;
          uint64_t old = overwrite && repeat ? replies[0] : x;
          uint64_t last = replies[repeat];
          uint64_t expected = (old + last) ^ (overwrite ? last : old);
          uint64_t got = abi == AIR_TARGET_X64_WIN64 ?
              ms(x, (uintptr_t)callback_ms) : fn(x, (uintptr_t)callback);
          assert(got == expected && calls == (unsigned)(1 + repeat));
        }
        assert(munmap(mem, code.size) == 0);
        air_machine_code_dispose(&code);
      }
      air_machine_code_dispose(&short_code);
    }
  }
  return 0;
}
