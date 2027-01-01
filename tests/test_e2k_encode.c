/* Reference bytes: MCST gas 2.41.0-29.023 (OpenE2K/binutils-gdb b4bebd94).
 * To regenerate the independent .text and compare (no e2k CPU required):
 *   ./test_e2k_encode --asm > oracle.s
 *   e2k-linux-as -mcpu=elbrus-v3 -mptr64 -o oracle.o oracle.s
 *   e2k-linux-objcopy -j .text -O binary oracle.o oracle.bin
 *   ./test_e2k_encode --bin | cmp - oracle.bin
 * These instructions test encoding, not an executable program. */
#include "../src/e2k_encode.h"
#include "../src/e2k_decode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define R air_e2k_r
#define U air_e2k_u5
#define I air_e2k_imm
#define P air_e2k_pred
#define A AIR_E2K_ALWAYS
#define S(n) air_e2k_reg(R(n))
#define ADD(slot, op, d, a, b) CHECK(air_e2k_add(&packet, slot, AIR_E2K_##op, d, a, b))
#define GOLD(asm_text, ...) do { \
  const uint32_t words[] = {__VA_ARGS__}; \
  golden(&packet, asm_text, words, sizeof(words)); \
  memset(&packet, 0, sizeof(packet)); \
} while (0)

static int print_asm, print_bin;
static unsigned checked;

static const uint64_t *channel(const uint64_t *d, unsigned ch) {
  return d + AIR_E2K_DEC_HEADER + ch * AIR_E2K_DEC_STRIDE;
}

static const char *name(const uint64_t *d, unsigned ch) {
  return (const char *)(uintptr_t)channel(d, ch)[AIR_E2K_DEC_NAME];
}

static void check_decode(const uint8_t *bytes, size_t size,
                         const AirE2kBundle *packet, const char *assembly) {
  uint64_t d[AIR_E2K_DEC_WORDS], empty[AIR_E2K_DEC_WORDS];
  memset(empty, 0x5a, sizeof(empty));
  memcpy(d, empty, sizeof(d));
  /* An incomplete read must never publish a partial record to the FFI. */
  for (size_t n = 0; n < size; ++n) {
    CHECK(!air_e2k_decode(bytes, n, d));
    CHECK(!memcmp(d, empty, sizeof(d)));
  }
  CHECK(air_e2k_decode(bytes, size, d) == size);
  CHECK(d[AIR_E2K_DEC_SS] == packet->ss && d[AIR_E2K_DEC_NOPS] == packet->nops);
  CHECK(d[AIR_E2K_DEC_CS0] == packet->cs0 && d[AIR_E2K_DEC_CS1] == packet->cs1);
  CHECK(d[AIR_E2K_DEC_WD] == packet->wd);
  CHECK(d[AIR_E2K_DEC_CHANNELS] == packet->channels && d[AIR_E2K_DEC_ALES] == packet->ales);
  CHECK(!(d[AIR_E2K_DEC_FLAGS] & AIR_E2K_D_UNKNOWN));
  for (unsigned ch = 0; ch < 6; ++ch) {
    const uint64_t *a = channel(d, ch);
    if (!(packet->channels & (1u << ch))) {
      CHECK(!name(d, ch));
      continue;
    }
    CHECK(name(d, ch) && strstr(assembly, name(d, ch)));
    CHECK(a[AIR_E2K_DEC_PRED] == packet->conditions[ch]);
    if (packet->wide & (1u << ch)) CHECK(a[AIR_E2K_DEC_VALUE] == packet->literals[ch]);
    CHECK(!!(a[AIR_E2K_DEC_ATTR] & AIR_E2K_D_LOAD) == !!(packet->loads & (1u << ch)));
    CHECK(!!(a[AIR_E2K_DEC_ATTR] & AIR_E2K_D_STORE) == !!(packet->stores & (1u << ch)));
    CHECK(!!(a[AIR_E2K_DEC_ATTR] & AIR_E2K_D_MERGE) == !!(packet->merges & (1u << ch)));
  }
}

static void golden(const AirE2kBundle *packet, const char *assembly,
                   const uint32_t *words, size_t size) {
  uint8_t bytes[64], untouched[64];
  CHECK(size <= sizeof(bytes));
  memset(bytes, 0xaa, sizeof(bytes));
  memcpy(untouched, bytes, sizeof(bytes));
  CHECK(air_e2k_pack(packet, NULL, 0) == size);
  CHECK(!air_e2k_pack(packet, bytes, size - 1));
  CHECK(!memcmp(bytes, untouched, sizeof(bytes)));
  CHECK(air_e2k_pack(packet, bytes, sizeof(bytes)) == size);
  for (size_t i = 0; i < size; ++i) {
    unsigned expected = (words[i / 4] >> (8 * (i % 4))) & 255;
    if (expected != bytes[i]) {
      fprintf(stderr, "%s: byte %u is %02x, expected %02x\n",
              assembly, (unsigned)i, bytes[i], expected);
      exit(1);
    }
  }
  CHECK(!memcmp(bytes + size, untouched + size, sizeof(bytes) - size));
  check_decode(bytes, size, packet, assembly);
  if (print_asm) printf("{ %s }\n", assembly);
  if (print_bin) CHECK(fwrite(bytes, 1, size, stdout) == size);
  ++checked;
}

static void oracle(void) {
  AirE2kBundle packet = {0};
  if (print_asm) puts(".text\n.ignore ld_st_style\n.ignore strict_delay");
  GOLD("nop 0", 0, 0);
  CHECK(air_e2k_nop(&packet, 5));
  GOLD("nop 5", 0x280, 0);
  CHECK(air_e2k_setwd(&packet, 16, 1, 0));
  GOLD("setwd wsz=16,nfx=1,dbl=0", 0x8011, 0, 0, 0x210);
  CHECK(air_e2k_setbn(&packet, 8, 7, 0));
  GOLD("setbn rbs=8,rsz=7,rcur=0", 0x8001, 0x440001c8);
  ADD(0, GETSP, R(8), 0, I(-16));
  CHECK(air_e2k_setbn(&packet, 8, 7, 0));
  CHECK(air_e2k_setwd(&packet, 16, 1, 1));
  CHECK(air_e2k_return(&packet));
  GOLD("setwd wsz=16,nfx=1,dbl=1; setbn rbs=8,rsz=7,rcur=0; "
       "return %ctpr3; getsp,0 -0x10,%dr8",
       0x0410c033, 0x58ecd588, 0xf0000000, 0x040001c8, 0x01c00000, 0, 0xfff00000, 0x218);
  CHECK(air_e2k_setwd(&packet, 50, 0, 1));
  CHECK(air_e2k_setbn(&packet, 32, 17, 0));
  GOLD("setwd wsz=50,nfx=0,dbl=1; setbn rbs=32,rsz=17,rcur=0",
       0x8011, 0x04000460, 0, 0x648);

  ADD(0, ADDD, R(3), R(1), S(2));
  GOLD("addd,0 %dr1,%dr2,%dr3", 0x04000001, 0x11818283);
  ADD(1, ADDD, R(12), R(0), I(31));
  ADD(0, ADDD, R(0), U(0), S(1));
  GOLD("addd,0 0,%dr1,%dr0; addd,1 %dr0,0x1f,%dr12",
       0x0c000012, 0x11c08180, 0x1180d48c, 0x001f0000);
  ADD(0, MULD, R(5), R(3), S(4));
  ADD(1, MOVTD, R(9), 0, S(0));
  GOLD("muld,0 %dr3,%dr4,%dr5; movtd,1 %dr0,%dr9",
       0x0c100012, 0x21838485, 0x61c08089, 0x01c00000);
  ADD(4, ADDD, R(3), U(7), I(UINT64_C(0x1122334455667788)));
  GOLD("addd,4 7,_f64 0x1122334455667788,%dr3",
       0x40000011, 0x11c7dc83, 0x11223344, 0x55667788);
  ADD(0, LDD, R(2), R(1), I(-8));
  ADD(2, STD, R(4), R(2), I(-16));
  GOLD("ldd,0 %dr1,-8,%dr2; std,2 %dr2,-16,%dr4",
       0x14000012, 0x6781d482, 0x2782d084, 0xfff8fff0);
  ADD(0, LDD, R(2), R(1), I(0x10000));
  ADD(2, STD, R(4), R(2), I(-0x10000));
  GOLD("ldd,0 %dr1,0x10000,%dr2; std,2 %dr2,-0x10000,%dr4",
       0x14000022, 0x6781d882, 0x2782d984, 0, 0xffff0000, 0x00010000);
  ADD(0, ADDD, air_e2k_g(15), U(1), I(2));
  ADD(1, ADDD, R(63), air_e2k_b(127), air_e2k_reg(air_e2k_g(8)));
  GOLD("addd,0 1,2,%dg15; addd,1 %db[127],%dg8,%dr63",
       0x0c000012, 0x11c1c2ef, 0x117fe8bf, 0);

  CHECK(air_e2k_movtd(&packet, 2, S(1)));
  GOLD("movtd,0 %dr1,%ctpr2", 0x04000001, 0x61c081d2);
  CHECK(air_e2k_movtd(&packet, 1, air_e2k_literal64(UINT64_C(0x1234567887654320))));
  GOLD("movtd,0 _f64 0x1234567887654320,%ctpr1",
       0x04000011, 0x61c0dcd1, 0x12345678, 0x87654320);
  CHECK(air_e2k_disp(&packet, 1, -176));
  GOLD("disp %ctpr1,.-176", 0x4001, 0x4fffffea);
  CHECK(air_e2k_ibranch(&packet, -184, A));
  GOLD("ibranch .-184", 0x5012, 0xc0000020, 0x0fffffe9, 0);
  CHECK(air_e2k_ibranch(&packet, 32, P(7, 1)));
  GOLD("ibranch .+32 ? ~%pred7", 0x5012, 0xc0000067, 4, 0);
  CHECK(air_e2k_ibranch(&packet, 0, A));
  CHECK(air_e2k_ipd(&packet, 2));
  GOLD("ipd 2; ibranch .", 0x5012, 0x80000020, 0, 0);
  CHECK(air_e2k_ct(&packet, 3, A));
  GOLD("ct %ctpr3", 0x1001, 0xc0000c20);
  CHECK(air_e2k_ct(&packet, 2, P(4, 0)));
  GOLD("ct %ctpr2 ? %pred4", 0x1001, 0xc0000844);
  CHECK(air_e2k_call(&packet, 1, 4, A));
  GOLD("call %ctpr1,wbs=4", 0x9012, 0xc0000420, 0x50000004, 0);
  CHECK(air_e2k_return(&packet));
  GOLD("return %ctpr3", 0x4001, 0xf0000000);

  CHECK(air_e2k_lock(&packet, AIR_E2K_LDD, R(16), R(13), 4));
  GOLD("ldd,0 %dr13,0,%dr16,mas=0x7; nop 4", 0x04008212, 0x678dc090, 0x60e00000, 0);
  CHECK(air_e2k_unlock(&packet, AIR_E2K_STD, R(17), R(13), -32));
  GOLD("std,2 %dr13,0,%dr17,mas=0x2; rbranch .-32",
       0x1000d024, 0xc0000100, 0x278dc091, 0x0ffffffc, 0x60008000, 0);
  ADD(0, CMPEDB, 3, R(0), S(1));
  GOLD("cmpedb,0 %dr0,%dr1,%pred3", 0x04000001, 0x21808143);
  ADD(0, ADDD, R(3), R(0), S(1));
  ADD(1, SUBD, R(0), R(2), I(7));
  CHECK(air_e2k_predicate(&packet, 0, 5, 0));
  CHECK(air_e2k_predicate(&packet, 1, 5, 1));
  GOLD("addd,0 %dr0,%dr1,%dr3 ? %pred5; subd,1 %dr2,7,%dr0 ? ~%pred5",
       0x0c010012, 0x11808183, 0x1382c780, 0x0d650000);
  CHECK(air_e2k_merge(&packet, 3, AIR_E2K_MERGED, R(0), R(1), S(2), 2, 1));
  GOLD("merged,3 %dr1,%dr2,%dr0,~%pred2", 0x20010011, 0x0f818280, 0, 0xc4e20000);
  ADD(0, RRD_IP, R(1), 0, I(0));
  GOLD("rrd,0 %ip,%dr1", 0x04100011, 0x3f81c081, 0x01c00000, 0);
  ADD(5, FDIVD, R(3), R(1), S(2));
  GOLD("fdivd,5 %dr1,%dr2,%dr3", 0x82000001, 0x49818283);
  ADD(1, FADDD, R(1), R(0), S(3));
  ADD(4, MULD, R(11), R(1), S(2));
  GOLD("faddd,1 %dr0,%dr3,%dr1; muld,4 %dr1,%dr2,%dr11",
       0x49000012, 0x31808381, 0x2181828b, 0x01c00000);

  ADD(0, ADDD, R(3), U(1), I(0x7fff));
  ADD(1, ADDD, R(5), R(4), I(0x4000));
  ADD(2, ADDD, R(7), R(2), I(-128));
  ADD(3, ADDD, R(9), R(8), I(-1));
  ADD(4, ADDD, R(5), R(6), I(-32));
  ADD(5, ADDD, R(13), R(2), I(32));
  GOLD("addd,0 1,0x7fff,%dr3; addd,1 %dr4,0x4000,%dr5; "
       "addd,2 %dr2,-0x80,%dr7; addd,3 %dr8,-1,%dr9; "
       "addd,4 %dr6,-32,%dr5; addd,5 %dr2,32,%dr13",
       0xfc000056, 0x11c1d483, 0x1184d085, 0x1182d587, 0x1188d189, 0x1186da85,
       0x1182db8d, 0, 0x20, 0xffffffe0, 0xff80ffff, 0x7fff4000);
  ADD(0, ADDD, R(3), U(1), I(0x10000));
  ADD(1, ADDD, R(5), R(4), I(0x4000));
  ADD(2, ADDD, R(7), R(2), I(-128));
  ADD(3, ADDD, R(9), R(8), I(UINT64_C(0x1122334455667788)));
  GOLD("addd,0 1,0x10000,%dr3; addd,1 %dr4,0x4000,%dr5; "
       "addd,2 %dr2,-0x80,%dr7; addd,3 %dr8,_f64 0x1122334455667788,%dr9",
       0x3c000044, 0x11c1db83, 0x1184d485, 0x1182d087, 0x1188dd89, 0,
       0x00010000, 0x11223344, 0x55667788, 0x4000ff80);
  ADD(3, ADDD, R(9), R(8), I(-32));
  ADD(2, ADDD, R(7), R(2), I(-32));
  ADD(1, ADDD, R(5), R(4), I(-32));
  ADD(0, ADDD, R(3), U(1), I(-32));
  GOLD("addd,0 1,-32,%dr3; addd,1 %dr4,-32,%dr5; "
       "addd,2 %dr2,-32,%dr7; addd,3 %dr8,-32,%dr9",
       0x3c000024, 0x11c1d483, 0x1184d485, 0x1182d487, 0x1188d489, 0xffe00000);
  ADD(0, SUBD, R(2), U(1), S(0));
  ADD(1, ADDD, R(3), R(0), I(1));
  ADD(2, ADDD, R(13), R(7), I(2));
  ADD(3, SUBD, R(9), U(5), S(6));
  CHECK(air_e2k_predicate(&packet, 0, 1, 0));
  CHECK(air_e2k_predicate(&packet, 1, 7, 1));
  CHECK(air_e2k_predicate(&packet, 2, 9, 1));
  CHECK(air_e2k_predicate(&packet, 3, 1, 0));
  GOLD("subd,0 1,%dr0,%dr2 ? %pred1; addd,1 %dr0,1,%dr3 ? ~%pred7; "
       "addd,2 %dr7,2,%dr13 ? ~%pred9; subd,3 5,%dr6,%dr9 ? %pred1",
       0x3c020034, 0x13c18082, 0x1180c183, 0x1187c28d, 0x13c58689, 0, 0x12694461, 0x04610967);
}

/* Additional decoder-only bytes assembled with MCST LCC 1.29.16's v5
 * assembler and checked with ldis. Never execute these as a program.
 * Use an unaligned buffer to exercise instruction inspection via U8*. */
static size_t read_words(uint64_t *d, const uint32_t *words, size_t size) {
  uint8_t storage[AIR_E2K_BUNDLE_MAX + 1], *bytes = storage + 1;
  CHECK(size <= AIR_E2K_BUNDLE_MAX);
  for (size_t i = 0; i < size; ++i) bytes[i] = (uint8_t)(words[i/4] >> (8*(i%4)));
  return air_e2k_decode(bytes, size, d);
}

static void decode_aux(void) {
  uint64_t d[AIR_E2K_DEC_WORDS];
#define READ(...) do { const uint32_t w[] = {__VA_ARGS__}; \
  CHECK(read_words(d, w, sizeof(w)) == sizeof(w)); } while (0)
#define BAD(...) do { const uint32_t w[] = {__VA_ARGS__}; \
  CHECK(!read_words(d, w, sizeof(w))); } while (0)
#define FIELD(ch, field) (channel(d, ch)[AIR_E2K_DEC_##field])
  READ(0x04000001, 0x61c081d2);
  CHECK(d[AIR_E2K_DEC_FLAGS] == AIR_E2K_D_MOVTD && d[AIR_E2K_DEC_PREP] == 2);
  CHECK(FIELD(0, DST) == 2 && FIELD(0, SRC2) == R(1) && (FIELD(0, ATTR) & AIR_E2K_D_CTPR));
  READ(0x4001, 0xa000001f);
  CHECK(d[AIR_E2K_DEC_FLAGS] == AIR_E2K_D_SDISP && d[AIR_E2K_DEC_PREP] == 2);
  CHECK(d[AIR_E2K_DEC_DELTA] == 31); /* system table index, NOT a branch */
  READ(0x4001, 0x10000013);
  CHECK(d[AIR_E2K_DEC_FLAGS] == AIR_E2K_D_PREF && d[AIR_E2K_DEC_DELTA] == 128);
  READ(0x4001, 0x1ffffff1);
  CHECK(d[AIR_E2K_DEC_FLAGS] == AIR_E2K_D_PREF && (int64_t)d[AIR_E2K_DEC_DELTA] == -128);
  READ(0x5012, 0x67, 0x0ffffffb, 0);
  CHECK(d[AIR_E2K_DEC_FLAGS] == (AIR_E2K_D_IBRANCH | AIR_E2K_D_SS));
  CHECK(d[AIR_E2K_DEC_COND] == P(7, 1) && (int64_t)d[AIR_E2K_DEC_DELTA] == -40);
  READ(0x24008013, 0xe78dc090, 0xe78ec091, 0x60601000);
  CHECK((FIELD(0, ATTR) & AIR_E2K_D_SM) && (FIELD(3, ATTR) & AIR_E2K_D_SM));
  CHECK(((FIELD(0, ATTR) >> AIR_E2K_D_MAS_SHIFT) & 127) == 3);
  CHECK(((FIELD(3, ATTR) >> AIR_E2K_D_MAS_SHIFT) & 127) == 32);
  READ(0x0c010012, 0x91808183, 0x1382c780, 0x0d650000);
  CHECK((FIELD(0, ATTR) & AIR_E2K_D_SM) && !(FIELD(1, ATTR) & AIR_E2K_D_SM));
  CHECK(FIELD(0, PRED) == P(5, 0) && FIELD(1, PRED) == P(5, 1));
  CHECK(FIELD(1, SRC2) == 0xc7 && FIELD(1, VALUE) == 7);
  READ(0x82000001, 0x51818283);
  CHECK(!strcmp(name(d, 5), "fsqrttd") && (FIELD(5, ATTR) >> AIR_E2K_D_ALES_SHIFT) == 0x01c0);
  READ(0x92400013, 0x6184c085, 0x51818283, 0x02c001c0);
  CHECK(!strcmp(name(d, 2), "ldqp") && !strcmp(name(d, 5), "fsqrttd"));
  READ(0x92408024, 0x6181c083, 0x2182c084, 0x02c002c0, 0x60020020, 0);
  CHECK(!strcmp(name(d, 2), "ldqp") && !strcmp(name(d, 5), "stqp"));
  CHECK((FIELD(2, ATTR) & AIR_E2K_D_DST_QP) && (FIELD(5, ATTR) & AIR_E2K_D_DST_QP));
  CHECK(((FIELD(2, ATTR) >> AIR_E2K_D_MAS_SHIFT) & 127) == 8);
  CHECK(((FIELD(5, ATTR) >> AIR_E2K_D_MAS_SHIFT) & 127) == 32);
  READ(0x45100012, 0x3d808182, 0x3fc08384, 0x02c002c0);
  CHECK(!strcmp(name(d, 0), "qppackdl") && !strcmp(name(d, 4), "qpswitchd"));
  CHECK((FIELD(0, ATTR) & AIR_E2K_D_SRC2_D) && (FIELD(4, ATTR) & AIR_E2K_D_SRC2_QP));
  CHECK(!(FIELD(4, ATTR) & AIR_E2K_D_SRC2_D));
  /* Well-framed unknown operations retain raw bits, unlike invalid framing. */
  READ(0x04000001, 0x7f808181);
  CHECK(!name(d, 0) && FIELD(0, ALS) == 0x7f808181);
  BAD(0x04000000, 0x11808182); /* missing middle */
  BAD(0x8001, 0);              /* setwd, no LTS0 */
  BAD(0x04000001, 0x1180d082); /* missing 16-bit LTS */
  BAD(0x04000011, 0x1180dd82, 0, 0); /* 64-bit LTS overreads base */
  BAD(0x04100001, 0x21808182); /* missing ALES0 */
  BAD(0x04010001, 0x11808182); /* missing CDS */
  BAD(0x04000071, 0x11808182); /* truncated 64-byte HS */
  CHECK(!air_e2k_decode(NULL, 64, d));
  CHECK(!air_e2k_decode((const uint8_t *)d, sizeof(d), NULL));
#undef FIELD
#undef BAD
#undef READ
}

/* Every scalar descriptor on every allowed channel must be distinguishable.
 * In particular, an extension or a compare selector can change the mnemonic
 * while leaving the channel and seven-bit opcode unchanged. */
static void decode_all_ops(void) {
  const char *names[AIR_E2K_OPCODE_COUNT] = {0};
  for (unsigned op = 0; op < AIR_E2K_OPCODE_COUNT; ++op) {
    for (unsigned ch = 0; ch < 6; ++ch) {
      if (!(air_e2k_channels((AirE2kOpcode)op) & (1u << ch))) continue;
      AirE2kBundle b = {0};
      unsigned dst = R(1);
      int merge = op == AIR_E2K_MERGES || op == AIR_E2K_MERGED;
      if (merge) {
        CHECK(air_e2k_merge(&b, ch, (AirE2kOpcode)op, dst, R(2), S(3), 9, 0));
      } else if (op == AIR_E2K_RWD) {
        dst = AIR_E2K_SR_LSR;
        CHECK(air_e2k_add(&b, ch, (AirE2kOpcode)op, dst, 0, S(3)));
      } else {
        AirE2kOperand src = op == AIR_E2K_RRD_IP ? I(0) : S(3);
        if (!air_e2k_add(&b, ch, (AirE2kOpcode)op, dst, R(2), src) &&
            !air_e2k_add(&b, ch, (AirE2kOpcode)op, dst, 0, src)) {
          dst = 11;
          CHECK(air_e2k_add(&b, ch, (AirE2kOpcode)op, dst, R(2), src));
        }
      }
      uint8_t bytes[64];
      uint64_t d[AIR_E2K_DEC_WORDS];
      size_t n = air_e2k_pack(&b, bytes, sizeof(bytes));
      CHECK(n && air_e2k_decode(bytes, n, d) == n);
      CHECK(name(d, ch) && channel(d, ch)[AIR_E2K_DEC_DST] == dst);
      CHECK(channel(d, ch)[AIR_E2K_DEC_PRED] == (merge ? P(9, 0) : 0));
      unsigned widths = channel(d, ch)[AIR_E2K_DEC_ATTR] &
                        (AIR_E2K_D_SRC1_D | AIR_E2K_D_SRC2_D | AIR_E2K_D_DST_D);
      if (op == AIR_E2K_LDB || op == AIR_E2K_STD || op == AIR_E2K_ADDD)
        CHECK(widths == (AIR_E2K_D_SRC1_D | AIR_E2K_D_SRC2_D | AIR_E2K_D_DST_D));
      if (op == AIR_E2K_STW || op == AIR_E2K_CMPEDB)
        CHECK(widths == (AIR_E2K_D_SRC1_D | AIR_E2K_D_SRC2_D));
      if (op == AIR_E2K_GETSP || op == AIR_E2K_SXT || op == AIR_E2K_FSTOIDTR ||
          op == AIR_E2K_RRD_IP || op == AIR_E2K_UMULX) CHECK(widths == AIR_E2K_D_DST_D);
      if (op == AIR_E2K_FDTOISTR || op == AIR_E2K_IDTOFS) CHECK(widths == AIR_E2K_D_SRC2_D);
      if (op == AIR_E2K_ADDS || op == AIR_E2K_ISTOFS) CHECK(widths == 0);
      if (names[op]) CHECK(!strcmp(names[op], name(d, ch)));
      names[op] = name(d, ch);
    }
    CHECK(names[op]);
    for (unsigned prev = 0; prev < op; ++prev) CHECK(strcmp(names[prev], names[op]));
  }
}

static void invalid(void) {
  AirE2kBundle packet = {0}, original;
#define REJECT(x) do { original = packet; CHECK(!(x)); \
  CHECK(!memcmp(&packet, &original, sizeof(packet))); } while (0)
  CHECK(!air_e2k_channels(AIR_E2K_OPCODE_COUNT));
  REJECT(air_e2k_setwd(&packet, 113, 1, 0));
  REJECT(air_e2k_setbn(&packet, 32, 8, 9));
  REJECT(air_e2k_nop(&packet, 8));
  REJECT(air_e2k_ipd(&packet, 4));
  REJECT(air_e2k_add(&packet, 0, AIR_E2K_ADDD, R(64), R(1), S(2)));
  REJECT(air_e2k_add(&packet, 0, AIR_E2K_ADDD, R(0), U(32), S(2)));
  REJECT(air_e2k_add(&packet, 0, AIR_E2K_ADDD, R(0), R(0), air_e2k_reg(air_e2k_g(32))));
  REJECT(air_e2k_add(&packet, 0, AIR_E2K_CMPEDB, 32, R(0), S(1)));
  REJECT(air_e2k_add(&packet, 0, AIR_E2K_ADDS, R(0), R(0), I(UINT64_C(0x100000000))));
  REJECT(air_e2k_add(&packet, 2, AIR_E2K_MULD, R(0), R(0), S(1)));
  REJECT(air_e2k_add(&packet, 6, AIR_E2K_ADDD, R(0), R(0), S(1)));
  REJECT(air_e2k_add(&packet, 0, AIR_E2K_MERGED, R(0), R(0), S(1)));
  REJECT(air_e2k_predicate(&packet, 0, 2, 0));
  REJECT(air_e2k_ibranch(&packet, 12, A));
  REJECT(air_e2k_ibranch(&packet, 0x40000000, A));
  REJECT(air_e2k_ibranch(&packet, -0x40000008, A));
  REJECT(air_e2k_disp(&packet, 0, -8));
  REJECT(air_e2k_call(&packet, 2, 3, A));
  REJECT(air_e2k_ct(&packet, 1, P(32, 0)));
  REJECT(air_e2k_movtd(&packet, 4, S(1)));
  CHECK(air_e2k_movtd(&packet, 1, S(1)));
  REJECT(air_e2k_predicate(&packet, 0, 2, 0));
  REJECT(air_e2k_ct(&packet, 1, A));
  REJECT(air_e2k_add(&packet, 0, AIR_E2K_ADDD, R(0), R(0), S(1)));
  packet = (AirE2kBundle){0};
  CHECK(air_e2k_setwd(&packet, 50, 0, 1));
  REJECT(air_e2k_setbn(&packet, 32, 18, 0));
  CHECK(air_e2k_setbn(&packet, 32, 17, 0));
  REJECT(air_e2k_add(&packet, 0, AIR_E2K_ADDD, R(0), air_e2k_b(0), S(1)));
  packet = (AirE2kBundle){0};
  ADD(0, LDB, air_e2k_b(0), R(0), I(0));
  REJECT(air_e2k_setbn(&packet, 32, 17, 0));
  REJECT(air_e2k_add(&packet, 5, AIR_E2K_STH, R(0), R(0), S(1)));
  ADD(2, STD, R(0), R(0), S(1));
  REJECT(air_e2k_add(&packet, 3, AIR_E2K_LDD, R(0), R(0), S(1)));
  packet = (AirE2kBundle){0};
  ADD(0, MULD, R(1), R(0), air_e2k_literal64(0));
  ADD(1, ADDD, R(2), R(0), air_e2k_literal64(0));
  REJECT(air_e2k_add(&packet, 2, AIR_E2K_ADDD, R(3), R(0), I(16)));
  REJECT(air_e2k_setwd(&packet, 4, 0, 1));
  CHECK(air_e2k_predicate(&packet, 1, 7, 1));
  uint8_t bytes[64];
  size_t n = air_e2k_pack(&packet, bytes, sizeof(bytes));
  size_t a = air_e2k_literal_offset(&packet, 0), b = air_e2k_literal_offset(&packet, 1);
  CHECK(a && b && a == b + 8 && a + 8 <= n && !air_e2k_literal_offset(&packet, 2));
  air_e2k_write_literal64(bytes + a, UINT64_C(0x0102030405060708));
  CHECK(!memcmp(bytes + a, "\004\003\002\001\010\007\006\005", 8));
  CHECK(!memcmp(bytes + b, "\0\0\0\0\0\0\0\0", 8));
  CHECK(!air_e2k_patch_disp(bytes, n, 8));

  packet = (AirE2kBundle){0};
  ADD(2, ADDD, R(2), U(0), S(1));
  CHECK(air_e2k_disp(&packet, 2, -0x40000000));
  REJECT(air_e2k_ct(&packet, 2, P(1, 0)));
  CHECK(air_e2k_ct(&packet, 1, P(1, 0)));
  n = air_e2k_pack(&packet, bytes, sizeof(bytes));
  CHECK(n == 16 && bytes[15] == 0x88);
  CHECK(!air_e2k_patch_disp(bytes, n - 1, 8));
  CHECK(!air_e2k_patch_disp(bytes, n, -1));
  CHECK(air_e2k_patch_disp(bytes, n, 0x3ffffff8));
  CHECK(!memcmp(bytes + 12, "\377\377\377\207", 4));
  CHECK(air_e2k_target_padding(0x1db8) == 0 && air_e2k_target_padding(0x1dc0) == 64);
  CHECK(air_e2k_target_padding(0x2e00) == 0 && air_e2k_target_padding(0x2ee0) == 288);
  CHECK(air_e2k_target_padding(0xff8) == 8 && air_e2k_target_padding(0x1000) == 0);
  uint8_t pad[288];
  CHECK(!air_e2k_pad(pad, 9));
  CHECK(air_e2k_pad(pad, sizeof(pad)));
  for (unsigned j = 0; j < sizeof(pad); ++j)
    CHECK(pad[j] == (j % 64 ? 0 : j == 256 ? 0x30 : 0x70));

  /* MCST gas -mcpu=elbrus-8c2 -mptr64 v5 oracle checks: 6-wide FP (ALC2/5),
   * fmax/fmin, and speculative mode (,sm). */
  packet = (AirE2kBundle){0};
  ADD(2, FADDD, R(3), R(1), S(2));
  ADD(5, FADDD, R(6), R(4), S(5));
  GOLD("faddd,2 %dr1,%dr2,%dr3; faddd,5 %dr4,%dr5,%dr6",
       0x92400013, 0x31818283, 0x31848586, 0x02c002c0);
  ADD(2, FMULD, R(3), R(1), S(2));
  ADD(5, FMULD, R(6), R(4), S(5));
  GOLD("fmuld,2 %dr1,%dr2,%dr3; fmuld,5 %dr4,%dr5,%dr6",
       0x92400013, 0x39818283, 0x39848586, 0x02c002c0);
  ADD(0, FMAXD, R(3), R(1), S(2));
  ADD(3, FMIND, R(6), R(4), S(5));
  GOLD("fmaxd,0 %dr1,%dr2,%dr3; fmind,3 %dr4,%dr5,%dr6",
       0x24000012, 0x37818283, 0x35848586, 0x00000000);
  ADD(0, ADDD, R(3), R(1), S(2));
  CHECK(air_e2k_speculative(&packet, 0));
  ADD(1, SUBD, R(6), R(4), S(5));
  CHECK(air_e2k_speculative(&packet, 1));
  GOLD("addd,0,sm %dr1,%dr2,%dr3; subd,1,sm %dr4,%dr5,%dr6",
       0x0c000012, 0x91818283, 0x93848586, 0x00000000);
  CHECK(air_e2k_nop(&packet, 1));
  CHECK(air_e2k_landp(&packet, 0, 1, 0, 0, 0));
  GOLD("nop 1; pass %pred1,@p0; pass %pred0,@p1; landp @p0,@p1,@p4; pass @p4,%pred0",
       0x00040080, 0x61604060);
  CHECK(air_e2k_add(&packet, 0, AIR_E2K_RWD, AIR_E2K_SR_LSR, 0, S(0)));
  GOLD("rwd,0 %dr0, %lsr",
       0x04100011, 0x3dc08083, 0x01c00000, 0x00000000);
  CHECK(air_e2k_add(&packet, 0, AIR_E2K_RWD, AIR_E2K_SR_LSR1, 0, S(1)));
  GOLD("rwd,0 %dr1, %lsr1",
       0x04100011, 0x3dc081c3, 0x01c00000, 0x00000000);
  ADD(0, ADDD, R(2), R(2), I(1));
  CHECK(air_e2k_ct_loop(&packet, 2));
  GOLD("addd,0 %dr2, 1, %dr2; ct %ctpr2 ? %NOT_LOOP_END; alc alcf=0, alct=1",
       0x04001012, 0xc00108a0, 0x1182c182, 0x00000000);

  /* MCST gas -march=elbrus-v5 DAM (mas=0x4 lock, mas=0x3 check, mas=0x1f dam_inv)
   * and AAU/APB (ldisp, aaurw*, bap, loop_mode + AAS mova*, fapb) golden checks. */
  ADD(0, LDD, R(2), R(0), I(0));
  CHECK(air_e2k_speculative(&packet, 0));
  CHECK(air_e2k_mas(&packet, 0, AIR_E2K_MAS_DAM_LOCK));
  ADD(3, LDD, R(3), R(1), I(8));
  CHECK(air_e2k_speculative(&packet, 3));
  CHECK(air_e2k_mas(&packet, 3, AIR_E2K_MAS_DAM_LOCK));
  REJECT(air_e2k_mas(&packet, 0, AIR_E2K_MAS_DAM_LOCK)); /* duplicate MAS */
  REJECT(air_e2k_setwd(&packet, 8, 1, 0));               /* CS1 busy with MAS */
  GOLD("ldd,0,sm %dr0, 0, %dr2, mas=0x4; ldd,3,sm %dr1, 8, %dr3, mas=0x4",
       0x24008013, 0xe780c082, 0xe781c883, 0x60800200);

  {
    AirE2kBundle bad_lk = {0};
    CHECK(air_e2k_add(&bad_lk, 2, AIR_E2K_LDD, R(2), R(0), I(0)));
    CHECK(air_e2k_speculative(&bad_lk, 2));
    CHECK(!air_e2k_mas(&bad_lk, 2, AIR_E2K_MAS_DAM_LOCK)); /* lock (,sm + mas=0x4) illegal on ALC2 */
  }
  ADD(2, LDD, R(2), R(0), I(0));
  CHECK(air_e2k_mas(&packet, 2, AIR_E2K_MAS_DAM_CHECK));
  ADD(5, LDD, R(3), R(1), I(8));
  CHECK(air_e2k_mas(&packet, 5, AIR_E2K_MAS_DAM_CHECK));
  GOLD("ldd,2 %dr0, 0, %dr2, mas=0x3; ldd,5 %dr1, 8, %dr3, mas=0x3",
       0x90008013, 0x6780c082, 0x6781c883, 0x6000c003);

  ADD(0, LDD, R(2), R(0), I(0));
  REJECT(air_e2k_mas(&packet, 0, AIR_E2K_MAS_DAM_CHECK)); /* check illegal on ALC0 */
  packet = (AirE2kBundle){0};
  CHECK(air_e2k_dam_inv(&packet, 2, air_e2k_g(16)));
  GOLD("std,2 0, 0, %dg16, mas=0x1f",
       0x10008012, 0x27c0c0f0, 0x6007c000, 0x00000000);

  CHECK(air_e2k_ldisp(&packet, 0xc0));
  GOLD("ldisp %ctpr2, 0xc0", 0x00004001, 0x90000018);

  CHECK(air_e2k_aaurw(&packet, 2, 1, air_e2k_g(16), air_e2k_aaincr(0)));
  CHECK(air_e2k_aaurw(&packet, 5, 1, air_e2k_g(17), air_e2k_aaind(0)));
  GOLD("aaurwd,2 %dg16, %aaincr0; aaurwd,5 %dg17, %aaind0",
       0x92408013, 0x1f000cf0, 0x1f0008f1, 0x600fc03f);

  CHECK(air_e2k_bap(&packet));
  GOLD("bap", 0x00001001, 0xd0000000);

  CHECK(air_e2k_loop_mode(&packet));
  ADD(0, ADDD, R(1), R(0), I(0x12345));
  ADD(1, MULD, R(4), R(2), S(3));
  CHECK(air_e2k_mova(&packet, 0, AIR_E2K_MOVA_D, 0, 0, 1, air_e2k_g(18)));
  CHECK(air_e2k_mova(&packet, 2, AIR_E2K_MOVA_D, 0, 0, 1, air_e2k_g(19)));
  GOLD("loop_mode; addd,0 %dr0, _f32s 0x12345, %dr1; muld,1 %dr2, %dr3, %dr4; "
       "movad,0 area=0, ind=0, am=1, be=0, %dg18; movad,2 area=0, ind=0, am=1, be=0, %dg19",
       0x0c201433, 0xc0005000, 0x1180d881, 0x21828384,
       0x01c0f200, 0xf3004001, 0x40010000, 0x00012345);

  {
    uint8_t apb[16];
    uint64_t dec[AIR_E2K_DEC_WORDS];
    uint32_t aps0 = air_e2k_fapb(1, 4, 16, 0, 1, 2, 5, 0);
    uint32_t aps1 = air_e2k_fapb(0, 3, 16, 0, 1, 1, 5, 0);
    CHECK(aps0 == 0x890012a0u && aps1 == 0x070011a0u);
    air_e2k_pack_apb(apb, aps0, 0, aps1, 0);
    CHECK(air_e2k_decode(apb, sizeof(apb), dec) == 16);
    CHECK(dec[AIR_E2K_DEC_FLAGS] == AIR_E2K_D_APB);
    CHECK(dec[AIR_E2K_DEC_HS] == aps0 && dec[AIR_E2K_DEC_CS1] == aps1);
  }
#undef REJECT
}

int main(int argc, char **argv) {
  print_asm = argc == 2 && !strcmp(argv[1], "--asm");
  print_bin = argc == 2 && !strcmp(argv[1], "--bin");
  CHECK(argc == 1 || print_asm || print_bin);
  oracle();
  decode_aux();
  decode_all_ops();
  invalid();
  if (argc == 1) printf("e2k: %u MCST gas golden bundles, %u scalar decodes and invariants passed\n",
                        checked, (unsigned)AIR_E2K_OPCODE_COUNT);
  return ferror(stdout) ? 1 : 0;
}
