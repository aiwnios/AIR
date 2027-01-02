#include "e2k_encode.h"
#include <string.h>

/* ISA reference: OpenE2K/relcc2 (8ec8ee6f), spec/isa/{bundle,control-transfer,
 * hwbugs}.md, spec/abi/registers.md. The independent byte oracle is MCST gas
 * 2.41.0-29.023 (OpenE2K/binutils-gdb b4bebd94), not an emulator. This file
 * keeps baseline scalar formats; v5/v6 extensions should add their own
 * channel and ALES constraints, not widen the masks below unconditionally. */
enum {
  LOAD = 1, STORE = 2, NARROW = 4, UNARY = 8, EXT = 16,
  CMP = 32, MERGE = 64, QP = 128
};
typedef struct { uint8_t opcode, channels, flags, extra; } Op;

/* NARROW describes src2, not the result: e.g. SXT produces 64 bits. */
#define OP(name, mn, code, mask, flags, extra) [AIR_E2K_##name] = {code, mask, flags, extra}
static const Op ops[AIR_E2K_OPCODE_COUNT] = {
#include "e2k_opcodes.inc"
};
#undef OP

enum {
  WITH_SS = 1, WITH_CS0 = 2, WITH_WD = 4, WITH_BN = 8,
  WITH_CALL = 16, WITH_IPD = 32, WITH_MOVTD = 64, WITH_MAS = 128
};
#define HAS_CS1 (WITH_WD | WITH_BN | WITH_CALL | WITH_MAS)
#define DEFAULT_ALES 0x01c0u
#define QP_ALES 0x02c0u

static unsigned pop6(unsigned mask) {
  mask -= (mask >> 1) & 0x55u;
  mask = (mask & 0x33u) + ((mask >> 2) & 0x33u);
  return (mask + (mask >> 4)) & 0xfu;
}

static int isreg(uint64_t x) {
  return x < 0xc0 || (x >= 0xe0 && x <= 0xff);
}

static int v4_wide_fp(AirE2kOpcode op) {
  return op >= AIR_E2K_FADDS && op <= AIR_E2K_FMULD;
}

unsigned air_e2k_channels(AirE2kOpcode op) {
  return (unsigned)op < AIR_E2K_OPCODE_COUNT ? ops[op].channels : 0;
}

unsigned air_e2k_channels_iset(AirE2kOpcode op, unsigned iset) {
  if ((unsigned)op >= AIR_E2K_OPCODE_COUNT) return 0;
  if (iset >= 4 && v4_wide_fp(op)) return 0x3fu;
  return ops[op].channels;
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
  if (b->ales_02c0 & 0x24u) ++l->middle; /* Explicit ALES2/5 before CS1. */
  /* ALES2 and ALES5 are implicit at the default extension value. */
  unsigned naa = !!(b->aa_mask & 3u) + !!(b->aa_mask & 12u) + pop6(b->aa_mask);
  unsigned nhalf = pop6(b->ales & 0x1bu) + naa;
  unsigned raw = l->middle + (nhalf + 1)/2 + l->nlit + l->ncds + b->npls;
  l->words = (raw + 1) & ~1u;
  return l->words <= 16;
}

static int accept(AirE2kBundle *b, const AirE2kBundle *trial) {
  Layout l;
  /* Fast upper-bound check avoids pack_literals()/layout() on ~90% of
   * scheduler trial placements while guaranteeing identical acceptance:
   * if at most 2 wide literals (including setwd) are present, LTS cannot
   * exceed 4 words; if the worst-case word count fits in 16, accept directly. */
  if (trial->wide || trial->npls || trial->aa_mask || (trial->ales_02c0 & 0x24u)) {
    unsigned nw = pop6(trial->wide);
    unsigned has_wd = !!(trial->flags & WITH_WD);
    if (trial->aa_mask || nw + has_wd > 2) {
      if (!layout(trial, &l)) return 0;
    } else {
      unsigned mid = 1u + !!(trial->flags & WITH_SS) + pop6(trial->channels) +
                     !!(trial->flags & WITH_CS0) + !!(trial->flags & HAS_CS1) +
                     !!(trial->ales_02c0 & 0x24u);
      unsigned worst = mid + (pop6(trial->ales & 0x1bu) + 1u) / 2u +
                       has_wd + 2u * nw + 3u + trial->npls;
      if (worst > 16u && !layout(trial, &l)) return 0;
    }
  }
  *b = *trial;
  return 1;
}

static int add_op(AirE2kBundle *b, unsigned ch, AirE2kOpcode op, unsigned dst,
                  unsigned a, AirE2kOperand x, unsigned merge, unsigned ctpr) {
  if (ch >= 6) return 0;
  unsigned legal = air_e2k_channels(op);
  int fp25 = v4_wide_fp(op) && (ch == 2 || ch == 5);
  if (!fp25 && !(legal & (1u << ch))) return 0;
  const Op *o = &ops[op];
  unsigned bit = 1u << ch;
  if (b->channels & bit || x.kind > 2 || a > 255 || dst > 255) return 0;
  if (!!(o->flags & MERGE) != !!merge) return 0;
  if ((o->flags & QP) && !(o->flags & (LOAD | STORE)) &&
      (x.kind || (!(o->flags & UNARY) && !isreg(a)))) return 0;

  /* ALC2 store conflicts with ALC3 load; ALC5 store with ALC0 load.
   * For aliases the scheduler must additionally preserve memory order. */
  if ((o->flags & STORE) && (b->loads & (ch == 2 ? 8u : 1u))) return 0;
  if ((o->flags & LOAD) && ((ch == 3 && (b->stores & 4)) ||
                            (ch == 0 && (b->stores & 32)))) return 0;

  unsigned based = 0;
  if (o->flags & CMP) {
    if (dst >= 32) return 0;
    dst |= (unsigned)o->extra << 5;
  } else if (op == AIR_E2K_RWD) {
    if (dst != AIR_E2K_SR_LSR && dst != AIR_E2K_SR_LSR1) return 0;
  } else if (!ctpr) {
    if (!isreg(dst) && !((o->flags & LOAD) && dst == AIR_E2K_EMPTY)) return 0;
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
  if ((o->flags & EXT) || fp25) t.ales |= bit;
  if (fp25) t.ales_02c0 |= bit;
  if (o->flags & QP) t.ales_02c0 |= bit;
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

int air_e2k_speculative(AirE2kBundle *b, unsigned ch) {
  unsigned bit = 1u << ch;
  if (ch >= 6 || !(b->channels & bit) || (b->stores & bit) ||
      (ch == 0 && (b->flags & WITH_MOVTD))) return 0;
  b->als[ch] |= 0x80000000u;
  return 1;
}

int air_e2k_landp(AirE2kBundle *b, unsigned dst, unsigned p0, unsigned neg0,
                  unsigned p1, unsigned neg1) {
  if (b->npls || dst >= 32 || p0 >= 32 || p1 >= 32 || neg0 > 1 || neg1 > 1) return 0;
  AirE2kBundle t = *b;
  /* PLS0 layout (E2K-v3..v6, verified against MCST LCC/gas):
   *   bits 30..24: ELP0 = 0b11_nnnnn (%pred[p0] -> @p0)
   *   bits 22..16: ELP1 = 0b11_nnnnn (%pred[p1] -> @p1)
   *   bits 15..14: CLP0 opc = 1 (landp)
   *   bit  13    : neg0;  bits 12..10: src0 = 0 (@p0)
   *   bit   9    : neg1;  bits  8..6 : src1 = 1 (@p1)
   *   bit   5    : vdst = 1 (write %pred[dst]); bits 4..0: pdst = dst */
  t.pls[0] = ((0x60u | p0) << 24) | ((0x60u | p1) << 16) |
             (1u << 14) | (neg0 << 13) | (neg1 << 9) | (1u << 6) | (1u << 5) | dst;
  t.npls = 1;
  return accept(b, &t);
}

int air_e2k_landp3(AirE2kBundle *b, unsigned dst, unsigned p0, unsigned neg0,
                   unsigned p1, unsigned neg1, unsigned p2, unsigned neg2) {
  if (b->npls || dst >= 32 || p0 >= 32 || p1 >= 32 || p2 >= 32 ||
      neg0 > 1 || neg1 > 1 || neg2 > 1) return 0;
  AirE2kBundle t = *b;
  t.pls[0] = ((0x60u | p0) << 24) | ((0x60u | p1) << 16) |
             (1u << 14) | (neg0 << 13) | (neg1 << 9) | (1u << 6);
  t.pls[1] = ((0x60u | p2) << 24) |
             (1u << 14) | (4u << 10) | (neg2 << 9) | (2u << 6) | (1u << 5) | dst;
  t.npls = 2;
  return accept(b, &t);
}

int air_e2k_landp4(AirE2kBundle *b, unsigned dst, unsigned p0, unsigned neg0,
                   unsigned p1, unsigned neg1, unsigned p2, unsigned neg2,
                   unsigned p3, unsigned neg3) {
  if (b->npls || dst >= 32 || p0 >= 32 || p1 >= 32 || p2 >= 32 || p3 >= 32 ||
      neg0 > 1 || neg1 > 1 || neg2 > 1 || neg3 > 1) return 0;
  AirE2kBundle t = *b;
  t.pls[0] = ((0x60u | p0) << 24) | ((0x60u | p1) << 16) |
             (1u << 14) | (neg0 << 13) | (neg1 << 9) | (1u << 6);
  t.pls[1] = ((0x60u | p2) << 24) | ((0x60u | p3) << 16) |
             (1u << 14) | (neg2 << 13) | (2u << 10) | (neg3 << 9) | (3u << 6);
  t.pls[2] = (1u << 14) | (4u << 10) | (5u << 6) | (1u << 5) | dst;
  t.npls = 3;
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

int air_e2k_ldisp(AirE2kBundle *b, int64_t delta) {
  return valid_delta(delta) && prepare(b, 2, (2u << 30) | (1u << 28) |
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
  int t9 = !ctpr && !call && cond >= 0x120 && cond <= 0x127;
  if (ctpr > 3 || (ctpr && ctpr == b->prepare) || (b->ss & 0x1ffu) ||
      (!t9 && cond != AIR_E2K_ALWAYS && (cond < 0x40 || cond > 0x7f))) return 0;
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

int air_e2k_ct_loop_ex(AirE2kBundle *b, unsigned ctpr, unsigned alcf) {
  if (!ctpr || ctpr > 3 || ctpr == b->prepare || (b->ss & 0x1ffu) || alcf > 1) return 0;
  AirE2kBundle t = *b;
  t.flags |= WITH_SS;
  if (!(t.flags & WITH_IPD)) t.ss |= 0xc0000000u;
  /* SS bit 16 = alct=1, bit 17 = alcf. */
  t.ss |= (alcf << 17) | (1u << 16) | (ctpr << 10) | AIR_E2K_NOT_LOOP_END;
  return accept(b, &t);
}

int air_e2k_ct_loop(AirE2kBundle *b, unsigned ctpr) {
  return air_e2k_ct_loop_ex(b, ctpr, 0);
}

int air_e2k_loop_mode(AirE2kBundle *b) {
  b->loop_mode = 1;
  return 1;
}

int air_e2k_bap(AirE2kBundle *b) {
  if (b->ss & (3u << 28)) return 0;
  AirE2kBundle t = *b;
  t.flags |= WITH_SS;
  if (!(t.flags & WITH_IPD)) t.ss |= 0xc0000000u;
  t.ss |= 1u << 28;
  return accept(b, &t);
}

static int mas_shift_for_channel(unsigned ch, unsigned *shift_out) {
  switch (ch) {
  case 0: *shift_out = 21; return 1;
  case 2: *shift_out = 14; return 1;
  case 3: *shift_out = 7;  return 1;
  case 5: *shift_out = 0;  return 1;
  default: return 0;
  }
}

int air_e2k_mas(AirE2kBundle *b, unsigned ch, unsigned mas) {
  unsigned shift = 0, bit = 1u << ch;
  if (!mas) return 1;
  if (ch >= 6 || mas > 0x7fu || !mas_shift_for_channel(ch, &shift)) return 0;
  if (!(b->channels & bit) || !((b->loads | b->stores) & bit)) return 0;
  if (b->flags & (WITH_WD | WITH_BN | WITH_CALL)) return 0;
  /* Enforce hardware DAM channel legality (relcc2 spec/isa/speculation.md):
   *  - lock load (mas=0x4 with ,sm): ALC0 or ALC3 only;
   *  - check load (mas=0x3 without ,sm): ALC2 or ALC5 only. */
  int is_load = !!(b->loads & bit);
  int is_sm = !!(b->als[ch] & 0x80000000u);
  if (is_load && is_sm && mas == AIR_E2K_MAS_DAM_LOCK && ch != 0 && ch != 3)
    return 0;
  if (is_load && !is_sm && mas == AIR_E2K_MAS_DAM_CHECK && ch != 2 && ch != 5)
    return 0;
  AirE2kBundle t = *b;
  if (!(t.flags & WITH_MAS)) {
    t.flags |= WITH_MAS;
    t.cs1 = 0x60000000u;
  }
  if ((t.cs1 >> shift) & 0x7fu) return 0;
  t.cs1 |= (uint32_t)mas << shift;
  return accept(b, &t);
}

int air_e2k_dam_inv(AirE2kBundle *b, unsigned ch, unsigned zero_reg) {
  if ((ch != 2 && ch != 5) || !isreg(zero_reg)) return 0;
  AirE2kBundle t = *b;
  if (!air_e2k_add(&t, ch, AIR_E2K_STD, zero_reg, air_e2k_u5(0), air_e2k_imm(0)) ||
      !air_e2k_mas(&t, ch, AIR_E2K_MAS_DAM_INV))
    return 0;
  *b = t;
  return 1;
}

int air_e2k_aaurw(AirE2kBundle *b, unsigned ch, int is64, unsigned src_reg,
                  unsigned aa_sel) {
  unsigned bit = 1u << ch;
  if ((ch != 2 && ch != 5) || (b->channels & bit) || !isreg(src_reg) ||
      aa_sel > 0xffffu || (b->flags & (WITH_WD | WITH_BN | WITH_CALL)))
    return 0;
  /* Like stores, ALC2 aaurw conflicts with ALC3 load; ALC5 with ALC0 load. */
  if (b->loads & (ch == 2 ? 8u : 1u)) return 0;
  if (src_reg < 0x80 && (b->flags & WITH_BN)) return 0;
  AirE2kBundle t = *b;
  if (src_reg < 0x80) t.based |= (uint8_t)bit;
  t.channels |= (uint8_t)bit;
  t.stores |= (uint8_t)bit;
  t.ales |= (uint8_t)bit;
  t.als[ch] = ((uint32_t)(is64 ? 0x1fu : 0x1eu) << 24) |
              ((uint32_t)aa_sel << 8) | src_reg;
  if (!(t.flags & WITH_MAS)) {
    t.flags |= WITH_MAS;
    t.cs1 = 0x60000000u;
  }
  unsigned shift = ch == 2 ? 14u : 0u;
  if ((t.cs1 >> shift) & 0x7fu) return 0;
  t.cs1 |= (uint32_t)AIR_E2K_MAS_AAURW << shift;
  return accept(b, &t);
}

int air_e2k_mova(AirE2kBundle *b, unsigned aa_ch, unsigned fmt, unsigned area,
                 unsigned ind_bytes, unsigned am, unsigned dst) {
  if (aa_ch >= 4 || (b->aa_mask & (1u << aa_ch)) || !isreg(dst) ||
      (fmt != AIR_E2K_MOVA_B && fmt != AIR_E2K_MOVA_H &&
       fmt != AIR_E2K_MOVA_W && fmt != AIR_E2K_MOVA_D &&
       fmt != AIR_E2K_MOVA_QP) ||
      area > 31u || ind_bytes > 31u || am > 1u)
    return 0;
  if (dst < 0x80 && (b->flags & WITH_BN)) return 0;
  AirE2kBundle t = *b;
  if (dst < 0x80) t.based |= 0x40u;
  t.aa_mask |= (uint8_t)(1u << aa_ch);
  t.aa_dst[aa_ch] = (uint8_t)dst;
  t.aa_op[aa_ch] = (uint16_t)((fmt << 12) | (area << 6) | (ind_bytes << 1) | am);
  t.flags |= WITH_SS;
  if (!(t.flags & WITH_IPD)) t.ss |= 0xc0000000u;
  t.ss |= 1u << (12u + aa_ch);
  return accept(b, &t);
}

uint32_t air_e2k_fapb(unsigned ct_or_dpl, unsigned fmt, unsigned mrng,
                      unsigned aad, unsigned incr, unsigned ind,
                      unsigned asz, unsigned abs) {
  return ((ct_or_dpl & 1u) << 31) | ((fmt & 7u) << 25) | ((mrng & 31u) << 20) |
         ((aad & 31u) << 15) | ((incr & 7u) << 12) | ((ind & 15u) << 8) |
         ((asz & 7u) << 5) | (abs & 31u);
}

void air_e2k_pack_apb(uint8_t out[16], uint32_t aps0, uint32_t disp0,
                      uint32_t aps1, uint32_t disp1) {
  out[0]  = (uint8_t)aps0;        out[1]  = (uint8_t)(aps0 >> 8);
  out[2]  = (uint8_t)(aps0 >> 16); out[3] = (uint8_t)(aps0 >> 24);
  out[4]  = (uint8_t)disp0;       out[5]  = (uint8_t)(disp0 >> 8);
  out[6]  = (uint8_t)(disp0 >> 16); out[7] = (uint8_t)(disp0 >> 24);
  out[8]  = (uint8_t)aps1;        out[9]  = (uint8_t)(aps1 >> 8);
  out[10] = (uint8_t)(aps1 >> 16); out[11] = (uint8_t)(aps1 >> 24);
  out[12] = (uint8_t)disp1;       out[13] = (uint8_t)(disp1 >> 8);
  out[14] = (uint8_t)(disp1 >> 16); out[15] = (uint8_t)(disp1 >> 24);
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
  if ((b->flags & WITH_SS) && ((b->ss & 0x1e0u) == 0x120u)) {
    static const uint8_t t9_ch[4] = {0, 1, 3, 4};
    unsigned idx = (b->ss & 0x1fu) >> 1;
    if (idx >= 4u || !(b->channels & (1u << t9_ch[idx]))) return 0;
  }
  Layout l;
  if (!layout(b, &l)) return 0;
  size_t size = l.words * 4;
  if (!out) return size;
  if (size > capacity) return 0;
  memset(out, 0, size);
  uint32_t hs = l.middle - 1;
  hs |= (l.words/2 - 1) << 4 | (uint32_t)b->nops << 7 |
        ((uint32_t)(b->loop_mode & 1u) << 10);
  hs |= !!(b->flags & WITH_SS) << 12 | !!(b->flags & WITH_CS0) << 14 |
        !!(b->flags & HAS_CS1) << 15;
  hs |= l.ncds << 16 | (uint32_t)b->npls << 18 | (uint32_t)b->ales << 20 | (uint32_t)b->channels << 26;
  put32(out, hs);
  unsigned pos = 1;
  if (b->flags & WITH_SS) put32(out + 4*pos++, b->ss);
  for (unsigned i = 0; i < 6; ++i)
    if (b->channels & (1u << i))
      put32(out + 4*pos++, b->als[i] | (uint32_t)l.codes[i] << 8);
  if (b->flags & WITH_CS0) put32(out + 4*pos++, b->cs0);
  if (b->ales_02c0 & 0x24u) {
    uint32_t hi = (b->ales_02c0 & 4u) ? QP_ALES : DEFAULT_ALES;
    uint32_t lo = (b->ales_02c0 & 32u) ? QP_ALES : DEFAULT_ALES;
    put32(out + 4*pos++, hi << 16 | lo);
  }
  if (b->flags & HAS_CS1) put32(out + 4*pos++, b->cs1);
  if ((b->ales & 0x1bu) || b->aa_mask) {
    uint16_t halves[10];
    unsigned nh = 0;
    for (unsigned ch = 0; ch < 6; ++ch) {
      if (!(b->ales & 0x1bu & (1u << ch))) continue;
      halves[nh++] = (uint16_t)((b->ales_02c0 & (1u << ch)) ? QP_ALES : DEFAULT_ALES);
    }
    if (b->aa_mask & 3u)
      halves[nh++] = (uint16_t)(((uint16_t)b->aa_dst[0] << 8) | b->aa_dst[1]);
    if (b->aa_mask & 12u)
      halves[nh++] = (uint16_t)(((uint16_t)b->aa_dst[2] << 8) | b->aa_dst[3]);
    for (unsigned k = 0; k < 4; ++k)
      if (b->aa_mask & (1u << k)) halves[nh++] = b->aa_op[k];
    for (unsigned i = 0; i < nh; i += 2)
      put32(out + 4*pos++, ((uint32_t)halves[i] << 16) | (i + 1 < nh ? halves[i + 1] : 0u));
  }
  /* CDS, PLS, and LTS are addressed backwards from the end of the packet.
   * Order from the end: CDS0..2, then PLS0..2, then LTS0..3. */
  pos = l.words;
  for (unsigned i = 0; i < l.ncds; ++i) put32(out + 4*--pos, l.cds[i]);
  for (unsigned i = 0; i < b->npls; ++i) put32(out + 4*--pos, b->pls[i]);
  for (unsigned i = 0; i < l.nlit; ++i) put32(out + 4*--pos, l.lts[i]);
  return size;
}

size_t air_e2k_literal_offset(const AirE2kBundle *b, unsigned channel) {
  Layout l;
  if (channel >= 6 || !(b->reloc & (1u << channel)) || !layout(b, &l)) return 0;
  return 4 * (l.words - l.ncds - b->npls - (l.codes[channel] & 3u) - 2);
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
  /* Allow DISP (op=0), IBRANCH (cp=0,op=0), and LDISP %ctpr2 (0x90000000). */
  if ((old & 0x30000000u) && (old & 0xf0000000u) != 0x90000000u) return 0;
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

#include "e2k_decode.inc"
