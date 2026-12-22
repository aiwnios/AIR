#undef NDEBUG
/* Compile with aarch64 GCC; run under native AArch64 or qemu-aarch64.
 * Tests AArch64 instruction selection (cmp imm, and/or/xor bitmask imm,
 * msub, csel/fcsel, arg-home elimination) and non-encodable fallbacks. */
#define _GNU_SOURCE
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <sys/mman.h>
#include "air/risc64_layout.h"

#define ARG(n) {.op=AIR_ARG,.type=AIR_I64,.imm=(n)}
#define FARG(n) {.op=AIR_ARG,.type=AIR_F64,.imm=(n)}
#define IMM(x) {.op=AIR_IMM,.type=AIR_I64,.imm=(uint64_t)(x)}
#define BIN(o,x,y) {.op=(o),.type=AIR_I64,.a=(x),.b=(y)}
#define ICMP(cc,x,y) {.op=AIR_ICMP,.type=AIR_BOOL,.a=(x),.b=(y),.aux=(cc)}
#define SEL(cond,tv,fv) {.op=AIR_SELECT,.type=AIR_I64,.a=(cond),.b=(tv),.c=(fv)}
#define FSEL(cond,tv,fv) {.op=AIR_SELECT,.type=AIR_F64,.a=(cond),.b=(tv),.c=(fv)}
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))

static void *emit_exec(AirFunction *f, AirAllocation *a, AirRiscCode *code,
                       const char *dump_path) {
  AirOffsets off = {0};
  const char *why = NULL;
  assert(air_valid(f) && air_optimize(f, a));
  assert(risc_generate(f, a, &off, code, &why));
  if (dump_path) {
    FILE *fp = fopen(dump_path, "wb");
    if (fp) {
      fwrite(code->bytes, 1, code->len, fp);
      fclose(fp);
    }
  }
  void *buf = mmap(NULL, code->len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(buf != MAP_FAILED);
  memcpy(buf, code->bytes, code->len);
  assert(!mprotect(buf, code->len, PROT_READ | PROT_EXEC));
  __builtin___clear_cache(buf, (char *)buf + code->len);
  free(off.value); free(off.end); free(off.block); free(off.blob_refs);
  return buf;
}

static void release_exec(void *buf, AirAllocation *a, AirRiscCode *code) {
  munmap(buf, code->len);
  free(a->last); free(a->reg); free(a->spill);
  free(code->bytes);
}

static int has_insn_mask(const AirRiscCode *c, uint32_t mask, uint32_t want) {
  for (unsigned i = 0; i + 4 <= c->len; i += 4) {
    if ((risc_read_word(c->bytes + i) & mask) == want) return 1;
  }
  return 0;
}

static void test_bitmask_encoder(void) {
  static const uint64_t ok[] = {
    0xffULL, 0xffffULL, 0xffffffffULL, 0x5555555555555555ULL,
    0xf00000000000000fULL, 0x00ff00ff00ff00ffULL, 0x0f0f0f0f0f0f0f0fULL,
    0x8000000000000001ULL, 1ULL, 1ULL << 63, ~1ULL,
  };
  static const uint64_t bad[] = {
    0ULL, UINT64_MAX, 5ULL, 0x101ULL, 0x1234ULL, 0x123456789abcdef0ULL,
    0x0000000000000015ULL, 0x8000000000000002ULL,
  };
  for (unsigned i = 0; i < ARRAY_SIZE(ok); i++) {
    uint32_t enc = 0;
    assert(arm_encode_bitmask(ok[i], &enc));
  }
  for (unsigned i = 0; i < ARRAY_SIZE(bad); i++) {
    uint32_t enc = 0;
    assert(!arm_encode_bitmask(bad[i], &enc));
  }
}

static void test_not_shifted_reg(void) {
  AirValue v[] = {ARG(0), {.op=AIR_BNOT,.type=AIR_I64,.a=0}};
  AirBlock b = {.start=0, .end=2, .exit=AIR_RET, .result=1};
  uint8_t pf[] = {0};
  AirFunction f = {.v=v,.nv=2,.block=&b,.nb=1,.argc=1,.param_f64=pf};
  AirAllocation a = {0};
  AirRiscCode code = {.rv=0};
  uint64_t (*fn)(uint64_t) = emit_exec(&f,&a,&code,NULL);
  /* ORN with Rn=ZR and explicit width-correct LSL #0 fields. */
  assert(has_insn_mask(&code,0xffe0ffe0u,0xaa2003e0u));
  assert(fn(0)==UINT64_MAX && fn(UINT64_MAX)==0);
  assert(fn(UINT64_C(0x8123456789abcdef))==UINT64_C(0x7edcba9876543210));
  release_exec((void *)fn,&a,&code);
}

static void test_and_imm_and_fallback(uint64_t mask, int expect_imm,
                                      const char *dump_path) {
  AirValue v[] = {ARG(0), IMM(mask), BIN(AIR_AND, 0, 1)};
  AirBlock b = {.start=0, .end=3, .exit=AIR_RET, .result=2};
  uint8_t pf[] = {0};
  AirFunction f = {.v=v, .nv=3, .block=&b, .nb=1, .argc=1, .param_f64=pf};
  AirAllocation a = {0};
  AirRiscCode c = {.rv=0};
  typedef uint64_t (*Fn)(uint64_t);
  Fn fn = (Fn)emit_exec(&f, &a, &c, dump_path);
  /* AND (imm) has top 9 bits = 100100100 (0x92000000 & 0xff800000) */
  int got_imm = has_insn_mask(&c, 0xff800000u, 0x92000000u);
  assert(got_imm == expect_imm);
  uint64_t probes[] = {0, UINT64_MAX, 0xdeadbeefcafebabeULL, 0x123456789abcdef0ULL, mask, ~mask};
  for (unsigned i = 0; i < ARRAY_SIZE(probes); i++)
    assert(fn(probes[i]) == (probes[i] & mask));
  release_exec((void *)fn, &a, &c);
}

static void test_cmp_imm_and_fallback(uint64_t imm, int expect_imm,
                                      const char *dump_path) {
  AirValue v[] = {ARG(0), IMM(imm), ICMP(AIR_CC_ULT, 0, 1)};
  AirBlock b = {.start=0, .end=3, .exit=AIR_RET, .result=2};
  uint8_t pf[] = {0};
  AirFunction f = {.v=v, .nv=3, .block=&b, .nb=1, .argc=1, .param_f64=pf};
  AirAllocation a = {0};
  AirRiscCode c = {.rv=0};
  typedef uint64_t (*Fn)(uint64_t);
  Fn fn = (Fn)emit_exec(&f, &a, &c, dump_path);
  /* SUBS XZR, Xn, #imm12 has mask 0xff80001f == 0xf100001f */
  int got_imm = has_insn_mask(&c, 0xff80001fu, 0xf100001fu);
  assert(got_imm == expect_imm);
  assert(fn(imm - 1) == 1);
  assert(fn(imm) == 0);
  assert(fn(imm + 1) == 0);
  assert(fn(UINT64_MAX) == 0);
  release_exec((void *)fn, &a, &c);
}

static void test_msub_dead_vs_live(const char *dump_path) {
  /* Dead mul feeding sub: a - b*c -> MSUB */
  {
    AirValue v[] = {ARG(0), ARG(1), ARG(2), BIN(AIR_MUL, 1, 2), BIN(AIR_SUB, 0, 3)};
    AirBlock b = {.start=0, .end=5, .exit=AIR_RET, .result=4};
    uint8_t pf[] = {0, 0, 0};
    AirFunction f = {.v=v, .nv=5, .block=&b, .nb=1, .argc=3, .param_f64=pf};
    AirAllocation a = {0};
    AirRiscCode c = {.rv=0};
    typedef int64_t (*Fn)(int64_t, int64_t, int64_t);
    Fn fn = (Fn)emit_exec(&f, &a, &c, dump_path);
    /* MSUB Xd, Xn, Xm, Xa: 0x9b008000 with mask 0xffe08000 */
    assert(has_insn_mask(&c, 0xffe08000u, 0x9b008000u));
    assert(fn(100, 7, 11) == 23);
    assert(fn(-5, 9, -4) == 31);
    release_exec((void *)fn, &a, &c);
  }
  /* Live mul used twice: (a - b*c) + b*c == a -> must NOT fuse into MSUB */
  {
    AirValue v[] = {
      ARG(0), ARG(1), ARG(2),
      BIN(AIR_MUL, 1, 2),
      BIN(AIR_SUB, 0, 3),
      BIN(AIR_ADD, 4, 3),
    };
    AirBlock b = {.start=0, .end=6, .exit=AIR_RET, .result=5};
    uint8_t pf[] = {0, 0, 0};
    AirFunction f = {.v=v, .nv=6, .block=&b, .nb=1, .argc=3, .param_f64=pf};
    AirAllocation a = {0};
    AirRiscCode c = {.rv=0};
    typedef int64_t (*Fn)(int64_t, int64_t, int64_t);
    Fn fn = (Fn)emit_exec(&f, &a, &c, NULL);
    assert(!has_insn_mask(&c, 0xffe08000u, 0x9b008000u));
    assert(fn(100, 7, 11) == 100);
    release_exec((void *)fn, &a, &c);
  }
}

static void test_csel_int_and_f64(const char *dump_path) {
  {
    AirValue v[] = {ARG(0), ARG(1), ARG(2), SEL(0, 1, 2)};
    AirBlock b = {.start=0, .end=4, .exit=AIR_RET, .result=3};
    uint8_t pf[] = {0, 0, 0};
    AirFunction f = {.v=v, .nv=4, .block=&b, .nb=1, .argc=3, .param_f64=pf};
    AirAllocation a = {0};
    AirRiscCode c = {.rv=0};
    typedef int64_t (*Fn)(int64_t, int64_t, int64_t);
    Fn fn = (Fn)emit_exec(&f, &a, &c, dump_path);
    /* CSEL Xd, Xn, Xm, NE: 0x9a801000 with mask 0xffe0fc00 */
    assert(has_insn_mask(&c, 0xffe0fc00u, 0x9a801000u));
    assert(fn(1, 42, 99) == 42);
    assert(fn(0, 42, 99) == 99);
    assert(fn(-7, 42, 99) == 42);
    release_exec((void *)fn, &a, &c);
  }
  {
    AirValue v[] = {ARG(0), FARG(1), FARG(2), FSEL(0, 1, 2)};
    AirBlock b = {.start=0, .end=4, .exit=AIR_RET, .result=3};
    uint8_t pf[] = {0, 1, 1};
    AirFunction f = {.v=v, .nv=4, .block=&b, .nb=1, .argc=3, .param_f64=pf, .ret_f64=1};
    AirAllocation a = {0};
    AirRiscCode c = {.rv=0};
    typedef double (*Fn)(int64_t, double, double);
    Fn fn = (Fn)emit_exec(&f, &a, &c, NULL);
    /* FCSEL Dd, Dn, Dm, NE: 0x1e601c00 with mask 0xffe0fc00 */
    assert(has_insn_mask(&c, 0xffe0fc00u, 0x1e601c00u));
    assert(fn(1, 1.5, -2.25) == 1.5);
    assert(fn(0, 1.5, -2.25) == -2.25);
    release_exec((void *)fn, &a, &c);
  }
}

static void test_stack_args_and_arg_homes(void) {
  /* 10 integer arguments: args 0..7 stay live in x0..x7, args 8..9 come from stack. */
  AirValue v[] = {
    ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), ARG(7), ARG(8), ARG(9),
    BIN(AIR_ADD, 0, 1), BIN(AIR_ADD, 10, 2), BIN(AIR_ADD, 11, 3), BIN(AIR_ADD, 12, 4),
    BIN(AIR_ADD, 13, 5), BIN(AIR_ADD, 14, 6), BIN(AIR_ADD, 15, 7), BIN(AIR_ADD, 16, 8),
    BIN(AIR_ADD, 17, 9),
  };
  AirBlock b = {.start=0, .end=19, .exit=AIR_RET, .result=18};
  uint8_t pf[10] = {0};
  AirFunction f = {.v=v, .nv=19, .block=&b, .nb=1, .argc=10, .param_f64=pf};
  AirAllocation a = {0};
  AirRiscCode c = {.rv=0};
  typedef int64_t (*Fn)(int64_t,int64_t,int64_t,int64_t,int64_t,int64_t,int64_t,int64_t,int64_t,int64_t);
  Fn fn = (Fn)emit_exec(&f, &a, &c, NULL);
  assert(fn(1, 2, 3, 4, 5, 6, 7, 8, 9, 10) == 55);
  assert(fn(10, 20, 30, 40, 50, 60, 70, 80, 90, 100) == 550);
  release_exec((void *)fn, &a, &c);
}

int main(int argc, char **argv) {
  const char *dir = argc > 1 ? argv[1] : NULL;
  char p1[256], p2[256], p3[256], p4[256];
  test_bitmask_encoder();
  test_not_shifted_reg();
  if (dir) {
    snprintf(p1, sizeof p1, "%s/and_imm.bin", dir);
    snprintf(p2, sizeof p2, "%s/cmp_imm.bin", dir);
    snprintf(p3, sizeof p3, "%s/msub.bin", dir);
    snprintf(p4, sizeof p4, "%s/csel.bin", dir);
  }
  test_and_imm_and_fallback(0xffULL, 1, dir ? p1 : NULL);
  test_and_imm_and_fallback(0xf00000000000000fULL, 1, NULL);
  test_and_imm_and_fallback(0x12345ULL, 0, NULL);
  test_and_imm_and_fallback(0x123456789abcdef0ULL, 0, NULL);
  test_cmp_imm_and_fallback(100ULL, 1, dir ? p2 : NULL);
  test_cmp_imm_and_fallback(4096ULL, 1, NULL);
  test_cmp_imm_and_fallback(0x12345ULL, 0, NULL);
  test_msub_dead_vs_live(dir ? p3 : NULL);
  test_csel_int_and_f64(dir ? p4 : NULL);
  test_stack_args_and_arg_homes();
  puts("ARM64_ISEL_PASS");
  return 0;
}
