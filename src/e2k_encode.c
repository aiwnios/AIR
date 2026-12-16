#include "e2k_encode.h"
#include <string.h>

/* ISA reference: OpenE2K/relcc2 (8ec8ee6f), spec/isa/{bundle,control-transfer,
 * hwbugs}.md, spec/abi/registers.md. The independent byte oracle is MCST gas
 * 2.41.0-29.023 (OpenE2K/binutils-gdb b4bebd94), not an emulator. This file
 * emits only baseline scalar formats; v5/v6 extensions should add their own
 * channel and ALES constraints, not widen the masks below unconditionally. */
enum {
  LOAD = 1, STORE = 2, NARROW = 4, UNARY = 8, EXT = 16,
  CMP = 32, MERGE = 64
};
typedef struct { uint8_t opcode, channels, flags, extra; } Op;

/* NARROW describes src2, not the result: e.g. SXT produces 64 bits. */
#define OP(name, code, mask, flags, extra) [AIR_E2K_##name] = {code, mask, flags, extra}
#define PAIR(name, code, mask, flags) \
  OP(name##S, code, mask, flags | NARROW, 0), OP(name##D, code+1, mask, flags, 0)
#define TEST(name, code, condition) \
  OP(name##SB, code, 0x1b, CMP | NARROW, condition), OP(name##DB, code+1, 0x1b, CMP, condition)
#define ONE(name, code, mask, flags, ext) OP(name, code, mask, (flags) | UNARY, ext)
static const Op ops[AIR_E2K_OPCODE_COUNT] = {
  PAIR(AND,  0x00, 0x3f, 0), PAIR(ANDN, 0x02, 0x3f, 0),
  PAIR(OR,   0x04, 0x3f, 0), PAIR(ORN,  0x06, 0x3f, 0),
  PAIR(XOR,  0x08, 0x3f, 0), PAIR(XORN, 0x0a, 0x3f, 0),
  OP(SXT,    0x0c, 0x3f, NARROW, 0), PAIR(MERGE, 0x0e, 0x3f, MERGE),
  PAIR(ADD,  0x10, 0x3f, 0), PAIR(SUB, 0x12, 0x3f, 0),
  PAIR(SCL,  0x14, 0x3f, 0), PAIR(SCR, 0x16, 0x3f, 0),
  PAIR(SHL,  0x18, 0x3f, 0), PAIR(SHR, 0x1a, 0x3f, 0),
  PAIR(SAR,  0x1c, 0x3f, 0), PAIR(GETF, 0x1e, 0x3f, 0),
  PAIR(MUL,  0x20, 0x1b, EXT),
  OP(UMULX,  0x22, 0x1b, EXT | NARROW, 0), OP(SMULX, 0x23, 0x1b, EXT | NARROW, 0),
  OP(UMULHD, 0x70, 0x1b, EXT, 0), OP(SMULHD, 0x71, 0x1b, EXT, 0),
  PAIR(UDIV, 0x40, 0x20, 0), PAIR(SDIV, 0x42, 0x20, 0),
  OP(LDB, 0x64, 0x2d, LOAD, 0), OP(LDH, 0x65, 0x2d, LOAD, 0),
  OP(LDW, 0x66, 0x2d, LOAD, 0), OP(LDD, 0x67, 0x2d, LOAD, 0),
  OP(STB, 0x24, 0x24, STORE, 0), OP(STH, 0x25, 0x24, STORE, 0),
  OP(STW, 0x26, 0x24, STORE, 0), OP(STD, 0x27, 0x24, STORE, 0),
  TEST(CMPE, 0x20, 2), TEST(CMPB, 0x20, 1), TEST(CMPBE, 0x20, 3),
  TEST(CMPL, 0x20, 6), TEST(CMPLE, 0x20, 7), TEST(CMPANDE, 0x22, 2),
  PAIR(FADD, 0x30, 0x1b, 0), PAIR(FSUB, 0x32, 0x1b, 0),
  PAIR(FMUL, 0x38, 0x1b, 0), PAIR(FDIV, 0x48, 0x20, EXT),
  ONE(FSQRTS, 0x4c, 0x20, EXT | NARROW, 0xc0),
  ONE(FSQRTID, 0x4d, 0x20, EXT, 0xc0), OP(FSQRTTD, 0x51, 0x20, EXT, 0),
  TEST(FCMPEQ, 0x2e, 0), TEST(FCMPLT, 0x2e, 1), TEST(FCMPLE, 0x2e, 2),
  TEST(FCMPUOD, 0x2e, 3), TEST(FCMPNEQ, 0x2e, 4),
  ONE(ISTOFS, 0x3c, 0x1b, NARROW, 0xc4), ONE(ISTOFD, 0x3e, 0x1b, NARROW, 0xc4),
  ONE(IDTOFS, 0x3f, 0x1b, 0, 0xc4), ONE(IDTOFD, 0x3d, 0x1b, 0, 0xc4),
  ONE(FSTOISTR, 0x3c, 0x1b, NARROW, 0xc2), ONE(FSTOIDTR, 0x3e, 0x1b, NARROW, 0xc2),
  ONE(FDTOISTR, 0x3f, 0x1b, 0, 0xc2), ONE(FDTOIDTR, 0x3d, 0x1b, 0, 0xc2),
  ONE(FSTOFD, 0x3e, 0x1b, NARROW, 0xc6), ONE(FDTOFS, 0x3f, 0x1b, 0, 0xc6),
  ONE(MOVTD, 0x61, 0x1b, 0, 0xc0), ONE(GETSP, 0x58, 1, NARROW | EXT, 0xec),
  ONE(RRD_IP, 0x3f, 1, EXT, 0x81),
  ONE(POPCNTS, 0x66, 0x12, NARROW, 0xc0), ONE(POPCNTD, 0x67, 0x12, 0, 0xc0),
  ONE(LZCNTS, 0x64, 0x12, NARROW, 0xc0), ONE(LZCNTD, 0x65, 0x12, 0, 0xc0),
  ONE(BITREVS, 0x26, 0x1b, NARROW, 0xc0), ONE(BITREVD, 0x27, 0x1b, 0, 0xc0)
};
#undef ONE
#undef TEST
#undef PAIR
#undef OP

enum {
  WITH_SS = 1, WITH_CS0 = 2, WITH_WD = 4, WITH_BN = 8,
  WITH_CALL = 16, WITH_IPD = 32, WITH_MOVTD = 64, WITH_MAS = 128
};
#define HAS_CS1 (WITH_WD | WITH_BN | WITH_CALL | WITH_MAS)
#define DEFAULT_ALES 0x01c0u

static unsigned pop6(unsigned mask) {
  mask -= (mask >> 1) & 0x55u;
  mask = (mask & 0x33u) + ((mask >> 2) & 0x33u);
  return (mask + (mask >> 4)) & 0xfu;
}

static int isreg(uint64_t x) {
  return x < 0xc0 || (x >= 0xe0 && x <= 0xff);
}

unsigned air_e2k_channels(AirE2kOpcode op) {
  return (unsigned)op < AIR_E2K_OPCODE_COUNT ? ops[op].channels : 0;
}

/* Signed literals are sign extended even for unsigned arithmetic. Express
 * the range checks in uint64_t arithmetic, including INT64_MIN. */
static int fits16(uint64_t v) { return v + 0x8000u < 0x10000u; }
static int fits32(uint64_t v) { return v + UINT64_C(0x80000000) < UINT64_C(0x100000000); }

typedef struct {
  uint32_t lts[4], cds[3];
  uint8_t codes[6];
  unsigned nlit, ncds, middle, words;
} Layout;

/* No heap or search tree. At most four 16-bit values fit the two low LTS
 * words (setwd owns word zero). Pack those first, then consecutive 64-bit
 * pairs, then the 32-bit literals including overflow from the halves.
 * The order depends only on channels, not a scheduler's insertion order. */
static int pack_literals(const AirE2kBundle *b, Layout *l) {
  unsigned halves = 2 * l->nlit, mask = b->wide;
  for (unsigned i = 0; i < 6; ++i) {
    unsigned bit = 1u << i;
    if (!(mask & bit) || (b->reloc & bit)) continue;
    for (unsigned j = 0; j < i; ++j) {
      if ((mask & (1u << j)) && !(b->reloc & (1u << j)) &&
          b->literals[j] == b->literals[i]) {
        mask &= ~bit;
        /* Forward an alias after its owner's code is known. */
        l->codes[i] = (uint8_t)(j + 1);
        break;
      }
    }
    if ((mask & bit) && halves < 4 && fits16(b->literals[i])) {
      unsigned n = halves >> 1, hi = 1u - (halves & 1);
      l->lts[n] |= (uint32_t)(uint16_t)b->literals[i] << (16 * hi);
      l->codes[i] = (uint8_t)(0xd0u | (hi << 2) | n);
      ++halves;
    }
  }
  l->nlit = (halves + 1) / 2;
  for (unsigned size = 2; size; --size) {
    for (unsigned i = 0; i < 6; ++i) {
      unsigned bit = 1u << i;
      if (!(mask & bit) || l->codes[i]) continue;
      if (size == 2 && !(b->reloc & bit) && fits32(b->literals[i])) continue;
      if (l->nlit + size > 4) return 0;
      l->codes[i] = (uint8_t)((size == 2 ? 0xdc : 0xd8) | l->nlit);
      l->lts[l->nlit++] = (uint32_t)b->literals[i];
      if (size == 2) l->lts[l->nlit++] = (uint32_t)(b->literals[i] >> 32);
    }
  }
  for (unsigned i = 0; i < 6; ++i)
    if (l->codes[i] && l->codes[i] <= 6) l->codes[i] = l->codes[l->codes[i]-1];
  return 1;
}

/* RLP/MRGC conditions in the same three-channel cluster share a half
 * syllable per predicate, with independent inversion bits. */
static unsigned pack_conditions(const AirE2kBundle *b, uint32_t *cds) {
  uint16_t entries[6];
  unsigned count = 0;
  for (unsigned i = 0; i < 6; ++i) {
    unsigned p = b->conditions[i];
    if (!p) continue;
    unsigned slot = i % 3, j = 0;
    unsigned key = ((b->merges & (1u << i)) ? 0x8000u : 0u) |
                   (i >= 3 ? 0x4000u : 0u) | 0x60u | (p & 31u);
    for (; j < count; ++j)
      if ((entries[j] & 0xc07fu) == key) break;
    if (j == count) entries[count++] = (uint16_t)key;
    entries[j] |= (uint16_t)((1u << (10 + slot)) | ((p & 0x20u) ? 1u << (7 + slot) : 0));
  }
  for (unsigned i = 0; i < count; ++i)
    cds[i / 2] |= (uint32_t)entries[i] << (16 * (1 - (i & 1)));
  return (count + 1) / 2;
}

static int layout(const AirE2kBundle *b, Layout *l) {
  memset(l, 0, sizeof(*l));
  if (b->flags & WITH_WD) l->lts[l->nlit++] = b->wd;
  if (b->wide && !pack_literals(b, l)) return 0;
  l->ncds = pack_conditions(b, l->cds);
  l->middle = 1 + !!(b->flags & WITH_SS) + pop6(b->channels)
                + !!(b->flags & WITH_CS0) + !!(b->flags & HAS_CS1);
  /* ALES2 and ALES5 are implicit at the default extension value. */
  unsigned nhalf = pop6(b->ales & 0x1bu);
  unsigned raw = l->middle + (nhalf + 1)/2 + l->nlit + l->ncds;
  l->words = (raw + 1) & ~1u;
  return l->words <= 16;
}

static int accept(AirE2kBundle *b, const AirE2kBundle *trial) {
  Layout l;
  /* At most 10 front words + 2 ALES + 3 CDS + setwd fit by
   * construction. Only other literals can overflow that budget. */
  if (trial->wide && !layout(trial, &l)) return 0;
  *b = *trial;
  return 1;
}

static int add_op(AirE2kBundle *b, unsigned ch, AirE2kOpcode op, unsigned dst,
                  unsigned a, AirE2kOperand x, unsigned merge, unsigned ctpr) {
  if (ch >= 6 || !(air_e2k_channels(op) & (1u << ch))) return 0;
  const Op *o = &ops[op];
  unsigned bit = 1u << ch;
  if (b->channels & bit || x.kind > 2 || a > 255 || dst > 255) return 0;
  if (!!(o->flags & MERGE) != !!merge) return 0;

  /* ALC2 store conflicts with ALC3 load; ALC5 store with ALC0 load.
   * For aliases the scheduler must additionally preserve memory order. */
  if ((o->flags & STORE) && (b->loads & (ch == 2 ? 8u : 1u))) return 0;
  if ((o->flags & LOAD) && ((ch == 3 && (b->stores & 4)) ||
                            (ch == 0 && (b->stores & 32)))) return 0;

  unsigned based = 0;
  if (o->flags & CMP) {
    if (dst >= 32) return 0;
    dst |= (unsigned)o->extra << 5;
  } else if (!ctpr) {
    if (!isreg(dst)) return 0;
    based = dst < 0x80;
  }
  if (o->flags & UNARY) {
    if (a || (op == AIR_E2K_RRD_IP && (x.kind != 1 || x.value))) return 0;
    a = o->extra;
  } else {
    based |= a < 0x80;
  }

  AirE2kBundle t = *b;
  unsigned src = 0;
  if (!x.kind) {
    if (!isreg(x.value)) return 0;
    src = (unsigned)x.value;
    based |= src < 0x80;
  } else {
    if (o->flags & NARROW) {
      if (x.kind == 2 || (x.value > UINT32_MAX && !fits32(x.value))) return 0;
      x.value = (uint32_t)x.value;
      if (x.value & 0x80000000u) x.value |= UINT64_C(0xffffffff00000000);
    }
    if (x.kind == 1 && x.value < 16) {
      src = 0xc0 + (unsigned)x.value;
    } else {
      t.wide |= bit;
      t.literals[ch] = x.value;
      if (x.kind == 2) t.reloc |= bit;
    }
  }
  if (based) {
    if (t.flags & WITH_BN) return 0;
    t.based |= bit;
  }
  if (merge) {
    t.merges |= bit;
    t.conditions[ch] = (uint8_t)merge;
  }
  if (ctpr) {
    t.flags |= WITH_MOVTD;
    t.prepare = (uint8_t)ctpr;
  }
  t.channels |= bit;
  if (o->flags & LOAD) t.loads |= bit;
  if (o->flags & STORE) t.stores |= bit;
  if (o->flags & EXT) t.ales |= bit;
  t.als[ch] = (uint32_t)o->opcode << 24 | a << 16 | src << 8 | dst;
  return accept(b, &t);
}

int air_e2k_add(AirE2kBundle *b, unsigned ch, AirE2kOpcode op, unsigned dst,
                unsigned a, AirE2kOperand x) {
  return add_op(b, ch, op, dst, a, x, 0, 0);
}

int air_e2k_predicate(AirE2kBundle *b, unsigned ch, unsigned pred, unsigned invert) {
  unsigned cond = air_e2k_pred(pred, invert);
  if (ch >= 6 || cond == AIR_E2K_INVALID || !(b->channels & (1u<<ch)) ||
      b->conditions[ch] || (ch == 0 && (b->flags & WITH_MOVTD))) return 0;
  AirE2kBundle t = *b;
  t.conditions[ch] = (uint8_t)cond;
  return accept(b, &t);
}

int air_e2k_merge(AirE2kBundle *b, unsigned ch, AirE2kOpcode op, unsigned dst,
                  unsigned a, AirE2kOperand x, unsigned pred, unsigned invert) {
  unsigned cond = air_e2k_pred(pred, invert);
  return cond != AIR_E2K_INVALID && add_op(b, ch, op, dst, a, x, cond, 0);
}

static int valid_span(unsigned cs1, unsigned wsz) {
  return (cs1 & 0x3f) + ((cs1 >> 6) & 0x3f) + 1 <= wsz;
}

int air_e2k_setwd(AirE2kBundle *b, unsigned wsz, unsigned nfx, unsigned dbl) {
  if ((b->flags & (WITH_WD | WITH_CALL | WITH_MAS)) || !wsz || wsz > 112 || nfx > 1 || dbl > 1 ||
      ((b->flags & WITH_BN) && !valid_span(b->cs1, wsz))) return 0;
  AirE2kBundle t = *b;
  t.flags |= WITH_WD;
  t.wd = wsz << 5 | nfx << 4 | dbl << 3;
  t.cs1 &= 0x0fffffffu;
  return accept(b, &t);
}

int air_e2k_setbn(AirE2kBundle *b, unsigned rbs, unsigned rsz, unsigned rcur) {
  if ((b->flags & (WITH_BN | WITH_CALL | WITH_MAS)) || b->based ||
      rbs > 63 || rsz > 63 || rcur > rsz) return 0;
  AirE2kBundle t = *b;
  t.flags |= WITH_BN;
  t.cs1 = (t.flags & WITH_WD ? 0 : 0x40000000u) | 1u << 26 | rbs | rsz << 6 | rcur << 12;
  if (!valid_span(t.cs1, t.flags & WITH_WD ? t.wd >> 5 : 112)) return 0;
  return accept(b, &t);
}

int air_e2k_nop(AirE2kBundle *b, unsigned cycles) {
  if (cycles > 7) return 0;
  b->nops = (uint8_t)cycles;
  return 1;
}

int air_e2k_ipd(AirE2kBundle *b, unsigned depth) {
  if (depth > 3 || (b->flags & WITH_IPD)) return 0;
  AirE2kBundle t = *b;
  t.flags |= WITH_SS | WITH_IPD;
  t.ss = (t.ss & 0x3fffffffu) | (uint32_t)depth << 30;
  return accept(b, &t);
}

static int valid_delta(int64_t delta) {
  return !(delta % 8) && delta >= -INT64_C(0x40000000) && delta < INT64_C(0x40000000);
}

static int can_prepare(const AirE2kBundle *b, unsigned ctpr) {
  return ctpr >= 1 && ctpr <= 3 && !b->prepare &&
         !((b->ss & 0x1ffu) && ((b->ss >> 10) & 3u) == ctpr);
}

static int prepare(AirE2kBundle *b, unsigned ctpr, uint32_t cs0) {
  if (!can_prepare(b, ctpr) || (b->flags & WITH_CS0)) return 0;
  AirE2kBundle t = *b;
  t.flags |= WITH_CS0;
  t.prepare = (uint8_t)ctpr;
  t.cs0 = cs0;
  return accept(b, &t);
}

int air_e2k_disp(AirE2kBundle *b, unsigned ctpr, int64_t delta) {
  return valid_delta(delta) && prepare(b, ctpr, (uint32_t)ctpr << 30 |
                                                  ((uint32_t)(delta / 8) & 0x0fffffffu));
}

int air_e2k_return(AirE2kBundle *b) {
  return prepare(b, 3, 0xf0000000u);
}

int air_e2k_movtd(AirE2kBundle *b, unsigned ctpr, AirE2kOperand x) {
  /* A predicated CTPR write traps on hardware even when gas accepts it. */
  return can_prepare(b, ctpr) && add_op(b, 0, AIR_E2K_MOVTD, 0xd0u + ctpr, 0, x, 0, ctpr);
}

static int transfer(AirE2kBundle *b, unsigned ctpr, unsigned cond, unsigned call,
                    unsigned wbs, int64_t delta) {
  if (ctpr > 3 || (ctpr && ctpr == b->prepare) || (b->ss & 0x1ffu) ||
      (cond != AIR_E2K_ALWAYS && (cond < 0x40 || cond > 0x7f))) return 0;
  AirE2kBundle t = *b;
  if (!ctpr) {
    if (t.flags & WITH_CS0 || !valid_delta(delta)) return 0;
    t.flags |= WITH_CS0;
    t.cs0 = (uint32_t)(delta / 8) & 0x0fffffffu;
  }
  if (call) {
    if (t.flags & HAS_CS1 || wbs < 4 || wbs >= 112) return 0;
    t.flags |= WITH_CALL;
    t.cs1 = 0x50000000u | wbs;
  }
  t.flags |= WITH_SS;
  if (!(t.flags & WITH_IPD)) t.ss |= 0xc0000000u;
  t.ss |= ctpr << 10 | cond;
  return accept(b, &t);
}

int air_e2k_ct(AirE2kBundle *b, unsigned ctpr, unsigned cond) {
  return ctpr && transfer(b, ctpr, cond, 0, 0, 0);
}

int air_e2k_call(AirE2kBundle *b, unsigned ctpr, unsigned wbs, unsigned cond) {
  return ctpr && transfer(b, ctpr, cond, 1, wbs, 0);
}

int air_e2k_ibranch(AirE2kBundle *b, int64_t delta, unsigned cond) {
  return transfer(b, 0, cond, 0, 0, delta);
}

/* MCST gas mas=7 on ALC0, mas=2 on ALC2. This is the v3-v6 sequence
 * measured against lcc (relcc2 spec/abi/atomics.md), not a CAS pseudo-op.
 * rbranch observes MLOCK only in the unlocking store's own SS. */
int air_e2k_lock(AirE2kBundle *b, AirE2kOpcode op, unsigned dst, unsigned base, unsigned wait) {
  AirE2kBundle t = {0};
  if (b->channels || b->flags || b->nops || op < AIR_E2K_LDB || op > AIR_E2K_LDD ||
      !isreg(base) || !air_e2k_add(&t, 0, op, dst, base, air_e2k_imm(0)) ||
      !air_e2k_nop(&t, wait)) return 0;
  t.flags |= WITH_MAS;
  t.cs1 = 0x60000000u | (7u << 21);
  return accept(b, &t);
}

int air_e2k_unlock(AirE2kBundle *b, AirE2kOpcode op, unsigned src, unsigned base, int64_t delta) {
  AirE2kBundle t = {0};
  if (b->channels || b->flags || b->nops || op < AIR_E2K_STB || op > AIR_E2K_STD ||
      !isreg(base) || !air_e2k_add(&t, 2, op, src, base, air_e2k_imm(0)) ||
      !air_e2k_ibranch(&t, delta, AIR_E2K_ALWAYS)) return 0;
  t.flags |= WITH_MAS;
  t.cs1 = 0x60000000u | (2u << 14);
  t.ss = 0xc0000000u | (8u << 5);
  return accept(b, &t);
}

static void put32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

size_t air_e2k_pack(const AirE2kBundle *b, uint8_t *out, size_t capacity) {
  Layout l;
  if (!layout(b, &l)) return 0;
  size_t size = l.words * 4;
  if (!out) return size;
  if (size > capacity) return 0;
  memset(out, 0, size);
  uint32_t hs = l.middle - 1;
  hs |= (l.words/2 - 1) << 4 | (uint32_t)b->nops << 7;
  hs |= !!(b->flags & WITH_SS) << 12 | !!(b->flags & WITH_CS0) << 14 |
        !!(b->flags & HAS_CS1) << 15;
  hs |= l.ncds << 16 | (uint32_t)b->ales << 20 | (uint32_t)b->channels << 26;
  put32(out, hs);
  unsigned pos = 1;
  if (b->flags & WITH_SS) put32(out + 4*pos++, b->ss);
  for (unsigned i = 0; i < 6; ++i)
    if (b->channels & (1u << i))
      put32(out + 4*pos++, b->als[i] | (uint32_t)l.codes[i] << 8);
  if (b->flags & WITH_CS0) put32(out + 4*pos++, b->cs0);
  if (b->flags & HAS_CS1) put32(out + 4*pos++, b->cs1);
  unsigned halves = pop6(b->ales & 0x1bu);
  for (unsigned i = 0; i < halves; i += 2)
    put32(out + 4*pos++, DEFAULT_ALES << 16 | (i+1 < halves ? DEFAULT_ALES : 0));
  /* CDS and LTS are addressed backwards. In particular a 64-bit literal
   * contains its high 32-bit word first, unlike 64-bit data in memory. */
  pos = l.words;
  for (unsigned i = 0; i < l.ncds; ++i) put32(out + 4*--pos, l.cds[i]);
  for (unsigned i = 0; i < l.nlit; ++i) put32(out + 4*--pos, l.lts[i]);
  return size;
}

size_t air_e2k_literal_offset(const AirE2kBundle *b, unsigned channel) {
  Layout l;
  if (channel >= 6 || !(b->reloc & (1u << channel)) || !layout(b, &l)) return 0;
  return 4 * (l.words - l.ncds - (l.codes[channel] & 3u) - 2);
}

void air_e2k_write_literal64(uint8_t *site, uint64_t value) {
  put32(site, (uint32_t)(value >> 32));
  put32(site + 4, (uint32_t)value);
}

int air_e2k_patch_disp(uint8_t *packet, size_t available, int64_t delta) {
  if (!packet || available < 8 || !valid_delta(delta)) return 0;
  uint32_t hs = get32(packet);
  unsigned len = 8 * (((hs >> 4) & 7) + 1);
  unsigned i = 1 + ((hs >> 12) & 1u) + pop6(hs >> 26);
  if (!(hs & (1u << 14)) || len > available || i > (hs & 15u) || i*4 >= len) return 0;
  uint8_t *site = packet + 4*i;
  uint32_t old = get32(site);
  if (old & 0x30000000u) return 0; /* neither DISP nor IBRANCH */
  put32(site, (old & 0xf0000000u) | ((uint32_t)(delta / 8) & 0x0fffffffu));
  return 1;
}

size_t air_e2k_target_padding(uintptr_t address) {
  unsigned page = (unsigned)(address & 4095u);
  if (page >= 0xdc0 && page < 0xe00) return 0xe00 - page;
  if (page >= 0xee0) return 0x1000 - page;
  return 0;
}

/* A 64-byte empty instruction skips eight times as much space as a
 * minimal NOP, without spending eight issue cycles on fall-through. */
int air_e2k_pad(uint8_t *site, size_t n) {
  if (n % 8 || (!site && n)) return 0;
  while (n) {
    size_t chunk = n > AIR_E2K_BUNDLE_MAX ? AIR_E2K_BUNDLE_MAX : n;
    memset(site, 0, chunk);
    site[0] = (uint8_t)((chunk / 8 - 1) << 4);
    site += chunk;
    n -= chunk;
  }
  return 1;
}
