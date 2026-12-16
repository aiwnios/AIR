/* Native e2k arithmetic differential. Compile with -DAIR_E2K_ARITH_REFERENCE
 * on a second architecture to independently reproduce the reference digest.
 * The native test always compiles AIR, maps the result RX, enters the guest
 * ABI through the gateway and checks each returned word against C. */
#define _GNU_SOURCE
#include "air/air.h"
#ifndef AIR_E2K_ARITH_REFERENCE
#include "../src/e2k_bridge.h"
#include <sys/mman.h>
#endif
#undef NDEBUG
#include <assert.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  AirOp op;
  AirType from, to;
  int aux;
  unsigned literal; /* 0: two arguments, 1: RHS constant, 2: LHS constant */
  uint64_t value;
  int select;  /* branchless comparison + select fusion */
} Case;

#define ON_TRUE UINT64_C(0x81234efab900aa11)
#define ON_FALSE UINT64_C(0x5e78261173ab30dd)

static const char *names[] = {
#define AIR_OPCODE(symbol, name) #name,
#include "air/opcodes.def"
#undef AIR_OPCODE
};

static const uint64_t ints[] = {
  0,1,2,3,7,31,32,63,64,65,127,128,255,256,
  0xffffffff,0x100000000,0x001fffffffffffff,0x0020000000000001,
  0x7fffffffffffffff,0x8000000000000000,0x8000000000000401,
  0xffffffffffffffff,0xfffffffffffffffd,0x5a5a123456789abc
};
static const uint64_t doubles[] = {
  0,0x8000000000000000,1,0x8000000000000001,0x0010000000000000,
  0x3fe0000000000000,0x3ff0000000000000,0xbff0000000000000,
  0x4008000000000000,0xc006000000000000,0x43dfffffffffffff,
  0x43e0000000000000,0xc3e0000000000000,0xc3e0000000000001,
  0x43efffffffffffff,0x43f0000000000000,0x7fefffffffffffff,
  0x7ff0000000000000,0xfff0000000000000,0x7ff8123456789abc,0xfff8000000000001
};
static const uint64_t singles[] = {
  0,0x80000000,1,0x80000001,0x00800000,0x3f000000,0x3f800000,0xbf800000,
  0x40400000,0xc0300000,0x5effffff,0x5f000000,0xdf000000,0xdf000001,
  0x5f7fffff,0x5f800000,0x7f7fffff,0x7f800000,0xff800000,0x7fc12345,0xffc00001
};
static unsigned functions, checks, failed;
static uint64_t digest = UINT64_C(0xcbf29ce484222325);
static uint64_t seed = UINT64_C(0xb78a043e8c99a3f1);

static uint64_t next_word(void) {
  seed ^= seed << 13;
  seed ^= seed >> 7;
  seed ^= seed << 17;
  return seed;
}

static uint64_t bits64(double x) { uint64_t u; memcpy(&u,&x,8); return u; }
static uint64_t bits32(float x) { uint32_t u; memcpy(&u,&x,4); return u; }
static double f64(uint64_t u) { double x; memcpy(&x,&u,8); return x; }
static float f32(uint64_t u) { uint32_t w = (uint32_t)u; float x; memcpy(&x,&w,4); return x; }
static int fp(AirType t) { return t == AIR_F32 || t == AIR_F64; }

static int nan_bits(AirType t, uint64_t x) {
  if (t == AIR_F32) return (x & UINT32_C(0x7fffffff)) > UINT32_C(0x7f800000);
  return (x & INT64_MAX) > UINT64_C(0x7ff0000000000000);
}

static uint64_t extend(uint64_t x, unsigned width, int sign) {
  if (!width || width == 64) return x;
  uint64_t bit = sign ? UINT64_C(1) << (width - 1) : 0;
  return ((x & ((UINT64_C(1) << width) - 1)) ^ bit) - bit;
}

/* Do not rely on the compiler or CPU providing a native 128-bit product. */
static uint64_t mulhi(uint64_t a, uint64_t b) {
  uint64_t lo = (uint64_t)(uint32_t)a * (uint32_t)b;
  uint64_t mid = (a >> 32) * (uint32_t)b + (lo >> 32);
  uint64_t mid2 = (uint32_t)a * (b >> 32) + (uint32_t)mid;
  return (a >> 32) * (b >> 32) + (mid >> 32) + (mid2 >> 32);
}

static uint64_t integer(Case c, uint64_t a, uint64_t b, uint64_t d) {
  unsigned shift = b & 63;
  /* The opcode, not the incoming carrier type, chooses signedness.
   * For example, SAR on u8(0x80) shifts -128, then truncates to u8. */
  a = extend(a,air_int_width(c.from),0);
  b = extend(b,air_int_width(c.from),0);
  int64_t x = (int64_t)extend(a,air_int_width(c.from),1);
  int64_t y = (int64_t)extend(b,air_int_width(c.from),1);
  switch (c.op) {
  case AIR_ZERO: return !a;
  case AIR_BNOT: return ~a;
  case AIR_NEG: return 0 - a;
  case AIR_SEXT: case AIR_ZEXT: return extend(a, 8*c.aux, c.op == AIR_SEXT);
  case AIR_ADD: return a + b;
  case AIR_SUB: return a - b;
  case AIR_MUL: return a * b;
  case AIR_UMULHI: return mulhi(a,b);
  case AIR_UDIV: return a / b;
  case AIR_UMOD: return a % b;
  case AIR_SDIV: return (uint64_t)(x / y);
  case AIR_SMOD: return (uint64_t)(x % y);
  case AIR_AND: return a & b;
  case AIR_OR: return a | b;
  case AIR_XOR: return a ^ b;
  case AIR_SHL: return a << shift;
  case AIR_SHR: return a >> shift;
  case AIR_SAR: return x < 0 ? ~(~(uint64_t)x >> shift) : (uint64_t)x >> shift;
  case AIR_SELECT: return a ? b : d;
  case AIR_ICMP:
    switch (c.aux) {
    case AIR_CC_EQ: return a == b;
    case AIR_CC_NE: return a != b;
    case AIR_CC_SLT: return x < y;
    case AIR_CC_SLE: return x <= y;
    case AIR_CC_SGT: return x > y;
    case AIR_CC_SGE: return x >= y;
    case AIR_CC_ULT: return a < b;
    case AIR_CC_ULE: return a <= b;
    case AIR_CC_UGT: return a > b;
    case AIR_CC_UGE: return a >= b;
    }
    break;
  default: break;
  }
  abort();
}

static uint64_t floating(Case c, uint64_t a, uint64_t b) {
  int single = c.from == AIR_F32;
  uint64_t sign = UINT64_C(1) << (single ? 31 : 63);
  if (c.op == AIR_BITCAST_F2I || c.op == AIR_BITCAST_I2F)
    return single || c.to == AIR_F32 ? (uint32_t)a : a;
  if (c.op == AIR_I2F)
    return c.to == AIR_F32 ? bits32((float)(int64_t)a) : bits64((double)(int64_t)a);
  if (c.op == AIR_U2F)
    return c.to == AIR_F32 ? bits32((float)a) : bits64((double)a);
  double x = single ? f32(a) : f64(a);
  double y = single ? f32(b) : f64(b);
  switch (c.op) {
  case AIR_FNEG: return a ^ sign;
  case AIR_FABS: return a & (sign - 1);
  case AIR_FADD: return single ? bits32(f32(a) + f32(b)) : bits64(x + y);
  case AIR_FSUB: return single ? bits32(f32(a) - f32(b)) : bits64(x - y);
  case AIR_FMUL: return single ? bits32(f32(a) * f32(b)) : bits64(x * y);
  case AIR_FDIV: return single ? bits32(f32(a) / f32(b)) : bits64(x / y);
  case AIR_FSQRT: return single ? bits32(sqrtf(f32(a))) : bits64(sqrt(x));
  case AIR_FCONVERT: return single ? bits64(x) : bits32((float)x);
  case AIR_F2I:
    if (nan_bits(c.from,a)) return 0;
    if (x >= 0x1p63) return INT64_MAX;
    if (x <= -0x1p63) return (uint64_t)INT64_MIN;
    return (uint64_t)(int64_t)x;
  case AIR_F2U:
    if (nan_bits(c.from,a) || x <= 0) return 0;
    if (x >= 0x1p64) return UINT64_MAX;
    return (uint64_t)x;
  case AIR_FCMP:
    if (nan_bits(c.from,a) || nan_bits(c.from,b)) return c.aux == AIR_CC_NE;
    switch (c.aux) {
    case AIR_CC_EQ: return x == y;
    case AIR_CC_NE: return x != y;
    case AIR_CC_SLT: return x < y;
    case AIR_CC_SLE: return x <= y;
    case AIR_CC_SGT: return x > y;
    case AIR_CC_SGE: return x >= y;
    }
    break;
  default: break;
  }
  abort();
}

#ifndef AIR_E2K_ARITH_REFERENCE
static _Alignas(16) uint8_t stack[16384];

static void *compile_fn(AirFunction *f, const char *label, size_t *len) {
  AirCompileError error = {0};
  AirMachineCode code = {0};
  if (!air_compile_detailed(AIR_TARGET_E2K,f,&code,NULL,&error)) {
    fprintf(stderr,"e2k compile %s: %s\n",label,error.message);
    exit(1);
  }
  *len = code.size;
  void *p = mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p != MAP_FAILED);
  memcpy(p,code.bytes,code.size);
  assert(!mprotect(p,code.size,PROT_READ|PROT_EXEC));
  __builtin___clear_cache((char *)p,(char *)p+code.size);
  air_machine_code_dispose(&code);
  return p;
}

static void *compile(Case c, size_t *len) {
  uint8_t params[3] = {fp(c.from),fp(c.from),0};
  AirValue v[7] = {{.op=AIR_ARG,.type=c.from,.imm=0},
                  {.op=AIR_ARG,.type=c.from,.imm=1},
                  {.op=AIR_ARG,.type=AIR_U64,.imm=2},
                  {.op=c.op,.type=c.to,.a=0,.b=1,.c=2,.aux=c.aux}};
  if (c.literal)
    v[2-c.literal] = (AirValue){.op=AIR_IMM,.type=c.from,.imm=c.value};
  if (c.select) {
    v[3] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=ON_TRUE};
    v[4] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=ON_FALSE};
    v[5] = (AirValue){.op=c.op,.type=AIR_BOOL,.a=0,.b=1,.aux=c.aux};
    v[6] = (AirValue){.op=AIR_SELECT,.type=AIR_U64,.a=5,.b=3,.c=4};
  }
  unsigned n = c.select ? 7 : 4;
  AirBlock b = {.end=n,.result=n-1,.exit=AIR_RET};
  AirFunction f = {.v=v,.nv=n,.block=&b,.nb=1,.argc=3,.param_f64=params,.ret_f64=fp(c.to)};
  return compile_fn(&f,names[c.op],len);
}

static uint64_t invoke(void *pc, uint64_t x, uint64_t y, uint64_t z) {
  int64_t args[3] = {(int64_t)x,(int64_t)y,(int64_t)z};
  AirE2kEntry e;
  assert(air_e2k_entry_begin(&e,air_e2k_thread(),(uintptr_t)pc,
                             (uintptr_t)(stack+sizeof(stack)),0,
                             (uintptr_t)air_e2k_guest_leave,3,args));
  uint64_t result = air_e2k_gateway(&e);
  assert(air_e2k_entry_end(&e) == AIR_E2K_ENTRY_DONE);
  return result;
}
#endif

static void exercise(Case c) {
  unsigned n = c.from == AIR_F32 ? AIR_ARRAY_COUNT(singles) :
               c.from == AIR_F64 ? AIR_ARRAY_COUNT(doubles) : AIR_ARRAY_COUNT(ints);
  const uint64_t *edge = c.from == AIR_F32 ? singles : c.from == AIR_F64 ? doubles : ints;
  if (getenv("AIR_E2K_TRACE"))
    fprintf(stderr,"case %u: %s %d -> %d aux %d lit %u\n",functions,names[c.op],
            c.from,c.to,c.aux,c.literal);
  functions++;
#ifndef AIR_E2K_ARITH_REFERENCE
  size_t len;
  void *pc = compile(c,&len);
  unsigned mismatches = 0;
#endif
  unsigned width = air_int_width(c.from);
  for (unsigned j = 0; j < n*n + 64; j++) {
    uint64_t x = j < n*n ? edge[j/n] : next_word();
    uint64_t y = j < n*n ? edge[j%n] : next_word();
    uint64_t z = next_word();
    if (c.literal == 1) y = c.value;
    if (c.literal == 2) x = c.value;
    if (c.from == AIR_F32) { x = (uint32_t)x; y = (uint32_t)y; }
    if (width && width < 64) {
      x = extend(x,width,air_int_signed(c.from));
      y = extend(y,width,air_int_signed(c.from));
    }
    /* Exclude zero divisors and signed overflow, for which the guest
     * arithmetic may trap and a C reference has no defined result. */
    if ((c.op == AIR_UDIV || c.op == AIR_UMOD || c.op == AIR_SDIV || c.op == AIR_SMOD) && !y)
      continue;
    if ((c.op == AIR_SDIV || c.op == AIR_SMOD) && x == (uint64_t)INT64_MIN && y == UINT64_MAX)
      continue;
    uint64_t expected = fp(c.from) || fp(c.to) ? floating(c,x,y) : integer(c,x,y,z);
    expected = extend(expected,air_int_width(c.to),air_int_signed(c.to));
    if (c.select) expected = expected ? ON_TRUE : ON_FALSE;
    /* Only arithmetic NaNs admit different payloads. Bitcasts, negation,
     * absolute value and every non-NaN result are bit-for-bit checks. */
    int any_nan = fp(c.to) && c.op != AIR_BITCAST_I2F && c.op != AIR_FNEG &&
                  c.op != AIR_FABS && nan_bits(c.to,expected);
#ifndef AIR_E2K_ARITH_REFERENCE
    uint64_t got = invoke(pc,x,y,z);
    if (got != expected && !(any_nan && nan_bits(c.to,got) &&
                              (c.to != AIR_F32 || got <= UINT32_MAX))) {
      if (!mismatches++)
        fprintf(stderr,"%s %d->%d aux=%d lit=%u x=%016" PRIx64 " y=%016" PRIx64
                " expected=%016" PRIx64 " got=%016" PRIx64 "\n",
                names[c.op],c.from,c.to,c.aux,c.literal,x,y,expected,got);
      failed++;
    }
#endif
    digest = (digest ^ (any_nan ? UINT64_MAX : expected)) * UINT64_C(0x100000001b3);
    checks++;
  }
#ifndef AIR_E2K_ARITH_REFERENCE
  assert(!munmap(pc,len));
#endif
}

/* A collection of single-operation tests cannot detect register lifetime
 * mistakes. Keep all lane results live, then reduce them in a binary tree.
 * At 128 lanes this crosses the direct bank, the software spill threshold
 * and the emitter's packet-region limit. */
static void compound(unsigned lanes) {
  enum { MAX_LANES = 128, CAP = 512 };
  static const AirOp ops[] = {AIR_ADD,AIR_SUB,AIR_MUL,AIR_UMULHI,AIR_AND,
                              AIR_XOR,AIR_OR,AIR_UDIV,AIR_SMOD};
  static const AirOp combine[] = {AIR_ADD,AIR_SUB,AIR_XOR};
  unsigned ids[MAX_LANES], n = 3;
  AirValue v[CAP] = {{.op=AIR_ARG,.type=AIR_U64},
                     {.op=AIR_ARG,.type=AIR_U64,.imm=1},
                     {.op=AIR_ARG,.type=AIR_U64,.imm=2}};
  for (unsigned j = 0; j < lanes; j++) {
    unsigned src = j % 3, imm = n++;
    v[imm] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=(next_word() & INT64_MAX) | 1};
    AirOp op = ops[next_word() % AIR_ARRAY_COUNT(ops)];
    v[n++] = (AirValue){.op=op,.type=AIR_U64,.a=src,.b=imm};
    if (j % 4 == 0) {
      unsigned value = n - 1, pred = n++;
      v[pred] = (AirValue){.op=AIR_ICMP,.type=AIR_BOOL,.a=value,.b=(src+1)%3,
                           .aux=(int)(next_word() % 10)};
      v[n++] = (AirValue){.op=AIR_SELECT,.type=AIR_U64,.a=pred,.b=src,.c=value};
    } else if (j % 4 == 1) {
      v[n] = (AirValue){.op=AIR_SHL,.type=AIR_U64,.a=n-1,.b=(src+2)%3};
      n++;
    }
    ids[j] = n - 1;
  }
  for (unsigned m = lanes; m > 1; m /= 2) {
    for (unsigned i = 0; i < m/2; i++) {
      AirOp op = combine[next_word() % AIR_ARRAY_COUNT(combine)];
      v[n] = (AirValue){.op=op,.type=AIR_U64,.a=ids[i],.b=ids[i+m/2]};
      ids[i] = n++;
    }
  }
  assert(n <= CAP && ids[0] == n-1);
  functions++;
#ifndef AIR_E2K_ARITH_REFERENCE
  AirValue work[CAP];
  memcpy(work,v,n*sizeof(*v));
  uint8_t params[3] = {0};
  AirBlock b = {.end=n,.result=n-1,.exit=AIR_RET};
  AirFunction f = {.v=work,.nv=n,.block=&b,.nb=1,.argc=3,.param_f64=params};
  size_t len;
  void *pc = compile_fn(&f,"compound",&len);
#endif
  for (unsigned j = 0; j < 64; j++) {
    uint64_t word[CAP];
    word[0] = next_word();
    word[1] = next_word();
    word[2] = j;
    for (unsigned k = 3; k < n; k++) {
      const AirValue *u = &v[k];
      Case c = {.op=u->op,.from=AIR_U64,.to=u->type,.aux=u->aux};
      word[k] = u->op == AIR_IMM ? u->imm : integer(c,word[u->a],word[u->b],word[u->c]);
    }
    uint64_t expected = word[n-1];
#ifndef AIR_E2K_ARITH_REFERENCE
    uint64_t got = invoke(pc,word[0],word[1],word[2]);
    if (got != expected && !failed++)
      fprintf(stderr,"compound: lanes=%u function=%u vector=%u expected=%016" PRIx64
              " got=%016" PRIx64 "\n",lanes,functions,j,expected,got);
#endif
    digest = (digest ^ expected) * UINT64_C(0x100000001b3);
    checks++;
  }
#ifndef AIR_E2K_ARITH_REFERENCE
  assert(!munmap(pc,len));
#endif
}

int main(void) {
  static const AirOp integer_ops[] = {
    AIR_ZERO,AIR_BNOT,AIR_NEG,AIR_ADD,AIR_SUB,AIR_MUL,AIR_UMULHI,
    AIR_SDIV,AIR_UDIV,AIR_SMOD,AIR_UMOD,AIR_AND,AIR_OR,AIR_XOR,
    AIR_SHL,AIR_SHR,AIR_SAR,AIR_SELECT};
  static const AirOp fp_ops[] = {
    AIR_FNEG,AIR_FABS,AIR_FADD,AIR_FSUB,AIR_FMUL,AIR_FDIV,AIR_FSQRT};
  static const AirType narrow[] = {AIR_I8,AIR_U8,AIR_I16,AIR_U16,AIR_I32,AIR_U32};
#define TEST(OP,FROM,TO,AUX) exercise((Case){.op=(OP),.from=(FROM),.to=(TO),.aux=(AUX)})
  for (unsigned i = 0; i < AIR_ARRAY_COUNT(integer_ops); i++)
    TEST(integer_ops[i],AIR_U64,AIR_U64,0);
  for (unsigned n = 1; n <= 4; n *= 2) {
    TEST(AIR_SEXT,AIR_U64,AIR_I64,(int)n);
    TEST(AIR_ZEXT,AIR_U64,AIR_U64,(int)n);
  }
  for (int cc = AIR_CC_EQ; cc <= AIR_CC_UGE; cc++) {
    TEST(AIR_ICMP,AIR_U64,AIR_BOOL,cc);
    exercise((Case){.op=AIR_ICMP,.from=AIR_U64,.to=AIR_BOOL,.aux=cc,.select=1});
  }
  for (unsigned j = 0; j < AIR_ARRAY_COUNT(narrow); j++) {
    AirType t = narrow[j];
    TEST(AIR_ADD,t,t,0);
    TEST(AIR_SUB,t,t,0);
    TEST(AIR_MUL,t,t,0);
    TEST(AIR_SAR,t,t,0);
    TEST(AIR_SHL,t,t,0);
    TEST(AIR_SHR,t,t,0);
    TEST(AIR_SDIV,t,t,0);
    TEST(AIR_SMOD,t,t,0);
    TEST(AIR_UDIV,t,t,0);
    TEST(AIR_UMOD,t,t,0);
    TEST(AIR_ICMP,t,AIR_BOOL,AIR_CC_ULT);
    TEST(AIR_ICMP,t,AIR_BOOL,AIR_CC_SLT);
  }
  for (unsigned i = 0; i < 2; i++) {
    AirType t = i ? AIR_F32 : AIR_F64;
    for (unsigned j = 0; j < AIR_ARRAY_COUNT(fp_ops); j++) TEST(fp_ops[j],t,t,0);
    for (int cc = AIR_CC_EQ; cc <= AIR_CC_SGE; cc++) {
      TEST(AIR_FCMP,t,AIR_BOOL,cc);
      exercise((Case){.op=AIR_FCMP,.from=t,.to=AIR_BOOL,.aux=cc,.select=1});
    }
    TEST(AIR_FCONVERT,t,i ? AIR_F64 : AIR_F32,0);
    TEST(AIR_F2I,t,AIR_I64,0);
    TEST(AIR_F2U,t,AIR_U64,0);
    TEST(AIR_I2F,AIR_I64,t,0);
    TEST(AIR_U2F,AIR_U64,t,0);
    TEST(AIR_BITCAST_I2F,AIR_U64,t,0);
    TEST(AIR_BITCAST_F2I,t,AIR_U64,0);
  }
  static const uint64_t divisors[] = {3,7,16,UINT64_C(0x123456789),UINT64_MAX-6};
  for (unsigned i = 0; i < AIR_ARRAY_COUNT(divisors); i++) {
    for (unsigned op = AIR_SDIV; op <= AIR_UMOD; op++)
      exercise((Case){(AirOp)op,AIR_U64,AIR_U64,0,1,divisors[i],0});
  }
  exercise((Case){AIR_SUB,AIR_U64,AIR_U64,0,2,UINT64_C(0x8877665544332211),0});
  exercise((Case){AIR_ADD,AIR_U64,AIR_U64,0,1,UINT64_C(0x8000000000000000),0});
  exercise((Case){AIR_SHL,AIR_U64,AIR_U64,0,1,65,0});
  exercise((Case){AIR_FMUL,AIR_F64,AIR_F64,0,2,UINT64_C(0x3fe0000000000000),0});
  exercise((Case){AIR_FSUB,AIR_F32,AIR_F32,0,1,UINT32_C(0xc0180000),0});
  for (unsigned lanes = 4; lanes <= 128; lanes *= 2)
    for (unsigned j = 0; j < 4; j++) compound(lanes);
#ifdef AIR_E2K_ARITH_REFERENCE
  printf("C reference: %u functions, %u vectors, digest=%016" PRIx64 "\n",functions,checks,digest);
#else
  printf("e2k arithmetic: %u functions, %u vectors, %u mismatches, reference=%016" PRIx64 "\n",
         functions,checks,failed,digest);
#endif
  return failed != 0;
}
