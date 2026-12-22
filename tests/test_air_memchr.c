/* AIR_MEMCHR: opcode in text, bytecode, interpreter and x64 lowering.
 * The native result is checked against libc memchr on the same buffer. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "air/air.h"
#include "air/bytecode.h"
#include "air/interpret.h"
#include "air/text.h"
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#include <unistd.h>
#endif

static AirFunction memchr_fn(AirValue *v, AirBlock *b, uint8_t *abi) {
  v[0] = (AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=0};
  v[1] = (AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=1};
  v[2] = (AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=2};
  v[3] = (AirValue){.op=AIR_MEMCHR,.type=AIR_U64,.a=0,.b=1,.c=2};
  b[0] = (AirBlock){.start=0,.end=4,.exit=AIR_RET,.result=3};
  return (AirFunction){.v=v,.nv=4,.block=b,.nb=1,.argc=3,.param_f64=abi};
}

/* Guest-memory form: write 01..08 at 0, then search for 5 in 8 bytes. */
static AirFunction store_memchr_fn(AirValue *v, AirBlock *b) {
  v[0] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=0};
  v[1] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_C(0x0807060504030201)};
  v[2] = (AirValue){.op=AIR_STORE,.type=AIR_U64,.a=0,.b=1,.aux=8};
  v[3] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=5};
  v[4] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=8};
  v[5] = (AirValue){.op=AIR_MEMCHR,.type=AIR_U64,.a=0,.b=3,.c=4};
  b[0] = (AirBlock){.start=0,.end=6,.exit=AIR_RET,.result=5};
  return (AirFunction){.v=v,.nv=6,.block=b,.nb=1};
}

/* Guest-memory form: "AB" at 0, then strlen(0) must be 2. */
static AirFunction store_strlen_fn(AirValue *v, AirBlock *b) {
  v[0] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=0};
  v[1] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_C(0x4241)};
  v[2] = (AirValue){.op=AIR_STORE,.type=AIR_U64,.a=0,.b=1,.aux=2};
  v[3] = (AirValue){.op=AIR_STRLEN,.type=AIR_U64,.a=0};
  b[0] = (AirBlock){.start=0,.end=4,.exit=AIR_RET,.result=3};
  return (AirFunction){.v=v,.nv=4,.block=b,.nb=1};
}

static AirFunction strlen_fn(AirValue *v, AirBlock *b, uint8_t *abi) {
  v[0] = (AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=0};
  v[1] = (AirValue){.op=AIR_STRLEN,.type=AIR_U64,.a=0};
  b[0] = (AirBlock){.start=0,.end=2,.exit=AIR_RET,.result=1};
  return (AirFunction){.v=v,.nv=2,.block=b,.nb=1,.argc=1,.param_f64=abi};
}

static void check_interpreter(void) {
  AirValue v[4];
  AirBlock b[1];
  uint8_t abi[3] = {0};
  AirFunction f = memchr_fn(v, b, abi);
  uint64_t args[3], result;
  /* The guest address space is zeroed and 64 bytes long. */
  args[0] = 4; args[1] = 0; args[2] = 8;
  assert(air_interpret_memory(&f, args, 3, 64, 64, &result) == AIR_INTERPRET_OK);
  assert(result == 4);
  args[1] = 9;
  assert(air_interpret_memory(&f, args, 3, 64, 64, &result) == AIR_INTERPRET_OK);
  assert(result == 0);
  args[1] = 0; args[2] = 0;
  assert(air_interpret_memory(&f, args, 3, 64, 64, &result) == AIR_INTERPRET_OK);
  assert(result == 0);
  args[2] = 128; /* beyond the guest region */
  assert(air_interpret_memory(&f, args, 3, 64, 64, &result) == AIR_INTERPRET_MEMORY_BOUNDS);

  AirValue sv[6];
  AirBlock sb[1];
  AirFunction sf = store_memchr_fn(sv, sb);
  assert(air_interpret_memory(&sf, NULL, 0, 64, 64, &result) == AIR_INTERPRET_OK);
  assert(result == 4);

  AirFunction tf = store_strlen_fn(sv, sb);
  assert(air_interpret_memory(&tf, NULL, 0, 64, 64, &result) == AIR_INTERPRET_OK);
  assert(result == 2);
  /* One argument form over the zeroed guest. */
  uint8_t abi1[1] = {0};
  AirFunction lf = strlen_fn(v, b, abi1);
  uint64_t arg = 7;
  assert(air_interpret_memory(&lf, &arg, 1, 64, 64, &result) == AIR_INTERPRET_OK);
  assert(result == 0);
  arg = 64;
  assert(air_interpret_memory(&lf, &arg, 1, 64, 64, &result) == AIR_INTERPRET_MEMORY_BOUNDS);
}

static void check_text_strlen(void) {
  static const char source[] =
    "air 3\nfn s u64 u64\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = strlen u64 0 0 0 0 0\nret 1\n";
  AirTextError error = {0};
  AirTextProgram *p = air_text_parse(source, sizeof source - 1, &error);
  assert(p && !error.message);
  AirFunction *f = air_text_function(p);
  assert(f && f->nv == 2 && f->v[1].op == AIR_STRLEN);
  AirMachineCode code = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, f, &code) && code.size);
  air_machine_code_dispose(&code);
  air_text_free(p);
}

static void check_text(void) {
  static const char source[] =
    "air 3\nfn m u64 u64 u64 u64\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n2 = arg u64 0 0 0 0 2\n"
    "3 = memchr u64 0 1 2 0 0\nret 3\n";
  AirTextError error = {0};
  AirTextProgram *p = air_text_parse(source, sizeof source - 1, &error);
  assert(p && !error.message);
  AirFunction *f = air_text_function(p);
  assert(f && f->nv == 4 && f->v[3].op == AIR_MEMCHR);
  AirMachineCode code = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, f, &code) && code.size);
  air_machine_code_dispose(&code);
  air_text_free(p);
}

static void check_bytecode(void) {
  AirValue v[6];
  AirBlock b[1];
  AirFunction f = store_memchr_fn(v, b);
  AirBytecodeBuffer bytes = {0};
  AirBytecodeError e;
  assert(air_bytecode_encode_memory(&f, 64, &bytes, &e) == AIR_BYTECODE_OK);
  AirBytecodeProgram *p = air_bytecode_decode(bytes.bytes, bytes.size, &e);
  assert(p && !e.message);
  uint64_t out = 0;
  AirBytecodeRunPath path = AIR_BYTECODE_PATH_NATIVE;
  for (int mode = AIR_BYTECODE_INTERPRET_ONLY; mode <= AIR_BYTECODE_ALLOW_HOST_JIT; ++mode) {
    assert(air_bytecode_run(p, NULL, 0, 64, (AirBytecodeRunMode)mode, &out, &path) ==
           AIR_INTERPRET_OK && path == AIR_BYTECODE_PATH_INTERPRETER && out == 4);
  }
  air_bytecode_program_free(p);
  air_bytecode_buffer_dispose(&bytes);

  AirValue tv[4];
  AirBlock tb[1];
  AirFunction tf = store_strlen_fn(tv, tb);
  assert(air_bytecode_encode_memory(&tf, 64, &bytes, &e) == AIR_BYTECODE_OK);
  p = air_bytecode_decode(bytes.bytes, bytes.size, &e);
  assert(p && !e.message);
  for (int mode = AIR_BYTECODE_INTERPRET_ONLY; mode <= AIR_BYTECODE_ALLOW_HOST_JIT; ++mode)
    assert(air_bytecode_run(p, NULL, 0, 64, (AirBytecodeRunMode)mode, &out, &path) ==
           AIR_INTERPRET_OK && out == 2);
  air_bytecode_program_free(p);
  air_bytecode_buffer_dispose(&bytes);
}

#if defined(__linux__) && defined(__x86_64__)
static void check_native(void) {
  AirValue v[4];
  AirBlock b[1];
  uint8_t abi[3] = {0};
  AirFunction f = memchr_fn(v, b, abi);
  AirMachineCode code = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, &f, &code) && code.size);
  void *p = mmap(NULL, code.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, code.bytes, code.size);
  __builtin___clear_cache((char *)p, (char *)p + code.size);
  assert(mprotect(p, code.size, PROT_READ | PROT_EXEC) == 0);
  uint64_t (*fn)(uint64_t, uint64_t, uint64_t) = p;
  unsigned char buf[256];
  for (unsigned seed = 0; seed < 400; seed++) {
    for (unsigned i = 0; i < sizeof buf; i++)
      buf[i] = (unsigned char)((seed * 37 + i * 13) % 251);
    unsigned at = seed % 128, len = seed % 129;
    unsigned char needle = (unsigned char)(seed * 7);
    const void *want = memchr(buf + at, needle, len);
    uint64_t got = fn((uint64_t)(uintptr_t)(buf + at), needle, len);
    if (got != (want ? (uint64_t)(uintptr_t)want : 0))
      fprintf(stderr, "seed=%u at=%u len=%u needle=%u got=%llx want=%llx\n", seed, at, len,
              needle, (unsigned long long)got, (unsigned long long)(uintptr_t)want);
    assert(got == (want ? (uint64_t)(uintptr_t)want : 0));
  }
  uint8_t abi1[1] = {0};
  AirFunction lf = strlen_fn(v, b, abi1);
  AirMachineCode lcode = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, &lf, &lcode) && lcode.size);
  void *q = mmap(NULL, lcode.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(q != MAP_FAILED);
  memcpy(q, lcode.bytes, lcode.size);
  __builtin___clear_cache((char *)q, (char *)q + lcode.size);
  assert(mprotect(q, lcode.size, PROT_READ | PROT_EXEC) == 0);
  uint64_t (*sl)(uint64_t) = q;
  char text[256];
  for (unsigned seed = 0; seed < 200; seed++) {
    unsigned len = seed % 200;
    for (unsigned i = 0; i < len; i++) text[i] = (char)('a' + (seed + i) % 26);
    text[len] = 0;
    assert(sl((uint64_t)(uintptr_t)text) == (uint64_t)strlen(text));
  }
  /* Page boundary: the second page is inaccessible, so any read past the
     first page faults. The scans must stop at the NUL/count. */
  long pg = sysconf(_SC_PAGESIZE);
  unsigned char *two = mmap(NULL, (size_t)pg * 2, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(two != MAP_FAILED);
  assert(mprotect(two + pg, (size_t)pg, PROT_NONE) == 0);
  unsigned char *edge = two + pg;
  memset(edge - 16, 'a', 16);
  edge[-1] = 0;
  assert(sl((uint64_t)(uintptr_t)(edge - 1)) == 0);
  edge[-2] = 'x';
  assert(sl((uint64_t)(uintptr_t)(edge - 2)) == 1);
  unsigned char *tail8 = edge - 8;
  for (unsigned i = 0; i < 8; i++) tail8[i] = 0x11;
  assert(fn((uint64_t)(uintptr_t)(edge - 8), 0x22, 8) == 0);
  edge[-3] = 0x77;
  uint64_t hm = fn((uint64_t)(uintptr_t)(edge - 8), 0x77, 8);
  if (hm != (uint64_t)(uintptr_t)(edge - 3))
    fprintf(stderr, "page memchr got=%llx want=%llx\n", (unsigned long long)hm,
            (unsigned long long)(uintptr_t)(edge - 3));
  assert(hm == (uint64_t)(uintptr_t)(edge - 3));
  assert(!munmap(two, (size_t)pg * 2));
  assert(!munmap(p, code.size));
  assert(!munmap(q, lcode.size));
  air_machine_code_dispose(&code);
  air_machine_code_dispose(&lcode);
}
#endif

int main(void) {
  check_interpreter();
  check_text();
  check_text_strlen();
  check_bytecode();
#if defined(__linux__) && defined(__x86_64__)
  check_native();
#endif
  printf("air memchr: text, bytecode, interpreter and native lowering agree\n");
  return 0;
}
