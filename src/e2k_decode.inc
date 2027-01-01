/* Included by e2k_encode.c so encoding and inspection use the exact same
 * descriptor array. This is a read-only decoder, not a simulator. Unknown
 * operations retain their original syllables for the HolyC formatter.
 *
 * Layout reference: OpenE2K/relcc2 8ec8ee6f, spec/isa/bundle.md. Oracle:
 * MCST LCC 1.29.16 ldis and GNU e2k-linux-objdump, tests/test_e2k_encode.c. */
#include "e2k_decode.h"
#define OP(name, mn, code, mask, flags, extra) [AIR_E2K_##name] = #mn
static const char *const mnemonics[AIR_E2K_OPCODE_COUNT] = {
#include "e2k_opcodes.inc"
};
#undef OP

/* src2 = c0..cf is inline. LTS starts just before the predicate syllables
 * and grows toward lower addresses. A 64-bit literal's HIGH word is at the
 * lower address. Reject references crossing the middle or the ALES/AAS. */
static int decode_literal(unsigned x, const uint8_t *end, unsigned words,
                          uint64_t *value) {
  if (x < 0xc0 || x >= 0xe0) return 1;
  if (x < 0xd0) {
    *value = x - 0xc0;
    return 1;
  }
  unsigned slot = x & 3u;
  if (slot >= words) return 0;
  uint32_t lo = get32(end - 4*(slot + 1));
  if (x < 0xd8) {
    if (slot >= 2) return 0;
    *value = (uint64_t)(int64_t)(int16_t)(lo >> ((x & 4u) ? 16 : 0));
  } else if (x < 0xdc) {
    *value = (uint64_t)(int64_t)(int32_t)lo;
  } else {
    if (slot == 3 || slot + 1 >= words) return 0;
    *value = lo | (uint64_t)get32(end - 4*(slot + 2)) << 32;
  }
  return 1;
}

/* Binutils ALOPF operand formats, not the mnemonic's last letter:
 * sxt is s,s,d, getsp is s,d, ldb is d,d,d but stb is d,d,s.
 * State reads and predicate results have no encoded scalar operand
 * in those positions. NARROW in the encoder describes only src2. */
static unsigned decode_widths(unsigned op, const Op *o) {
#if AIR_EXPERIMENTAL_E2K_PACKED
  if (o->flags & QP) {
    if (o->flags & (LOAD | STORE) || op == AIR_E2K_QPPACKDL)
      return AIR_E2K_D_DST_QP | AIR_E2K_D_SRC1_D | AIR_E2K_D_SRC2_D;
    if (op == AIR_E2K_QPSWITCHD) return AIR_E2K_D_DST_QP | AIR_E2K_D_SRC2_QP;
    return AIR_E2K_D_DST_QP | AIR_E2K_D_SRC1_QP | AIR_E2K_D_SRC2_QP;
  }
#endif
  unsigned src = (o->flags & NARROW) ? 0 : AIR_E2K_D_SRC2_D;
  unsigned dst = src ? AIR_E2K_D_DST_D : 0;
  if (op == AIR_E2K_RRD_IP) return AIR_E2K_D_DST_D;
  if (op == AIR_E2K_SXT || op == AIR_E2K_UMULX || op == AIR_E2K_SMULX ||
      op == AIR_E2K_GETSP || op == AIR_E2K_ISTOFD || op == AIR_E2K_FSTOIDTR ||
      op == AIR_E2K_FSTOFD) dst = AIR_E2K_D_DST_D;
  if ((o->flags & CMP) || ((o->flags & STORE) && op != AIR_E2K_STD) ||
      op == AIR_E2K_IDTOFS || op == AIR_E2K_FDTOISTR || op == AIR_E2K_FDTOFS)
    dst = 0;
  if (src && !(o->flags & UNARY)) src |= AIR_E2K_D_SRC1_D;
  return src | dst;
}

static int decode_als(uint64_t *out, unsigned ch, unsigned ales,
                      const uint8_t *end, unsigned words) {
  uint64_t *d = out + AIR_E2K_DEC_HEADER + ch * AIR_E2K_DEC_STRIDE;
  uint32_t raw = (uint32_t)d[AIR_E2K_DEC_ALS];
  unsigned code = (raw >> 24) & 127u;
  unsigned a = (raw >> 16) & 255u, x = (raw >> 8) & 255u, dst = raw & 255u;
  unsigned ext = (unsigned)(out[AIR_E2K_DEC_ALES] >> ch) & 1u;
  uint64_t attr = (uint64_t)ales << AIR_E2K_D_ALES_SHIFT;
  if (ext) attr |= EXT;
  if (raw >> 31) attr |= AIR_E2K_D_SM;
  if ((out[AIR_E2K_DEC_FLAGS] & AIR_E2K_D_MAS) && ch % 3 != 1) {
    static const unsigned shift[] = {21, 0, 14, 7, 0, 0};
    attr |= ((out[AIR_E2K_DEC_CS1] >> shift[ch]) & 127) << AIR_E2K_D_MAS_SHIFT;
  }
  const char *name = NULL;
  if (!ext || ales == DEFAULT_ALES || ales == QP_ALES) {
    /* The channel, extension and operand format all disambiguate opcodes.
     * E.g. 0x21 is a compare OR muld. A mnemonic alone is not a decoder. */
    for (unsigned i = 0; i < AIR_E2K_OPCODE_COUNT; ++i) {
      const Op *o = ops + i;
      int fp25 = v4_wide_fp((AirE2kOpcode)i) && (ch == 2 || ch == 5);
      unsigned mask = fp25 ? 0x3fu : o->channels;
      int want_ext = (o->flags & EXT) || fp25;
      int want_02c0 = fp25
#if AIR_EXPERIMENTAL_E2K_PACKED
                      || !!(o->flags & QP)
#endif
                      ;
      if (code != o->opcode || !(mask & (1u << ch)) ||
          want_ext != (int)ext ||
          want_02c0 != (ext && ales == QP_ALES) ||
          ((o->flags & UNARY) && o->extra != a) ||
          ((o->flags & CMP) && o->extra != dst >> 5)) continue;
      if (i == AIR_E2K_RRD_IP) {
        if (x != 0xc0) continue;
        attr |= AIR_E2K_D_IP;
      }
      if (i == AIR_E2K_MOVTD && dst >= 0xd1 && dst <= 0xd3) {
        if (ch != 0) continue;
        dst -= 0xd0;
        out[AIR_E2K_DEC_PREP] = dst;
        out[AIR_E2K_DEC_FLAGS] |= AIR_E2K_D_MOVTD;
        attr |= AIR_E2K_D_CTPR;
      }
      if (o->flags & CMP) dst &= 31;
      name = mnemonics[i];
      attr |=
#if AIR_EXPERIMENTAL_E2K_PACKED
          (o->flags & ~QP)
#else
          o->flags
#endif
          | decode_widths(i, o);
      break;
    }
  }
#if !AIR_EXPERIMENTAL_E2K_PACKED
  if (!name && ales == QP_ALES) {
    /* These v5 QP forms occur in native helpers, not v3 AIR scalar code.
     * The QP high half aliases the same numbered scalar register. */
    if (code == 0x61 && (0x2d & (1u << ch))) {
      name = "ldqp"; attr |= LOAD | AIR_E2K_D_DST_QP;
    } else if (code == 0x21 && (0x24 & (1u << ch))) {
      name = "stqp"; attr |= STORE | AIR_E2K_D_DST_QP;
    } else if (code == 0x3d && (0x1b & (1u << ch))) {
      name = "qppackdl"; attr |= AIR_E2K_D_DST_QP;
    } else if (code == 0x3f && a == 0xc0 && (0x1b & (1u << ch))) {
      name = "qpswitchd"; attr |= UNARY | AIR_E2K_D_DST_QP | AIR_E2K_D_SRC2_QP;
    }
    if (name && !(attr & UNARY)) attr |= AIR_E2K_D_SRC1_D | AIR_E2K_D_SRC2_D;
  }
#endif
  if (!name && ext && ales == DEFAULT_ALES && (ch == 2 || ch == 5) &&
      ((attr >> AIR_E2K_D_MAS_SHIFT) & 127u) == AIR_E2K_MAS_AAURW &&
      (code == 0x1eu || code == 0x1fu)) {
    name = (code == 0x1fu) ? "aaurwd" : "aaurws";
    attr |= STORE | UNARY | (code == 0x1fu ? AIR_E2K_D_DST_D : 0u);
    d[AIR_E2K_DEC_NAME] = (uintptr_t)name;
    d[AIR_E2K_DEC_ATTR] = attr;
    d[AIR_E2K_DEC_DST] = dst;
    d[AIR_E2K_DEC_SRC1] = a;
    d[AIR_E2K_DEC_SRC2] = 0xc0u;
    d[AIR_E2K_DEC_VALUE] = ((uint64_t)a << 8) | x;
    return 1;
  }
  if (name && !decode_literal(x, end, words, &d[AIR_E2K_DEC_VALUE])) return 0;
  d[AIR_E2K_DEC_NAME] = (uintptr_t)name;
  d[AIR_E2K_DEC_ATTR] = attr;
  d[AIR_E2K_DEC_DST] = dst;
  d[AIR_E2K_DEC_SRC1] = a;
  d[AIR_E2K_DEC_SRC2] = x;
  return 1;
}

static void decode_cds(uint64_t *out, unsigned entry) {
  unsigned base = (entry & 0x4000) ? 3 : 0;
  if (entry & 0x2000) out[AIR_E2K_DEC_FLAGS] |= AIR_E2K_D_UNKNOWN;
  for (unsigned j = 0; j < 3; ++j) {
    if (!(entry & (1u << (10 + j)))) continue;
    uint64_t *d = out + AIR_E2K_DEC_HEADER + (base + j) * AIR_E2K_DEC_STRIDE;
    /* RLP guards the operation; MRGC chooses the second source of MERGE.
     * Keep non-register conditions explicit rather than calling them pred0. */
    if ((entry & 0x60) != 0x60 || d[AIR_E2K_DEC_PRED] ||
        !!(entry & 0x8000) != !!(d[AIR_E2K_DEC_ATTR] & MERGE)) {
      out[AIR_E2K_DEC_FLAGS] |= AIR_E2K_D_UNKNOWN;
      continue;
    }
    d[AIR_E2K_DEC_PRED] = air_e2k_pred(entry & 31, (entry >> (7 + j)) & 1);
  }
}

static int decode_control(uint64_t *d, const uint8_t *end, unsigned words) {
  uint32_t hs = (uint32_t)d[AIR_E2K_DEC_HS], ss = (uint32_t)d[AIR_E2K_DEC_SS];
  uint32_t cs0 = (uint32_t)d[AIR_E2K_DEC_CS0], cs1 = (uint32_t)d[AIR_E2K_DEC_CS1];
  unsigned flags = 0, ct = (ss >> 10) & 3, cond = ss & 0x1ff;
  if (hs & (1u << 12)) {
    flags |= AIR_E2K_D_SS;
    d[AIR_E2K_DEC_IPD] = ss >> 30; /* Absence of SS is not explicit ipd 0. */
    d[AIR_E2K_DEC_CT] = ct;
    d[AIR_E2K_DEC_COND] = cond;
    if (ct && cond) flags |= AIR_E2K_D_CT;
    /* Allow SS bit 16..17 (alc alct/alcf) paired with ct ? %NOT_LOOP_END,
     * SS bit 28 (bap), and SS bits 12..15 (type-0 AAS mova* channels). */
    uint32_t ss_unk = ss & 0x3ffff200u;
    if (ct && cond == AIR_E2K_NOT_LOOP_END) ss_unk &= ~(3u << 16);
    if (ss & (1u << 28)) { flags |= AIR_E2K_D_BAP; ss_unk &= ~(1u << 28); }
    if (!(ss & (1u << 20)) && (ss & 0xf000u)) {
      flags |= AIR_E2K_D_MOVA;
      ss_unk &= ~0xf000u;
    }
    if (ss_unk) flags |= AIR_E2K_D_UNKNOWN;
  }
  if (hs & (1u << 14)) {
    unsigned cp = cs0 >> 30, op = (cs0 >> 28) & 3;
    d[AIR_E2K_DEC_PREP] = cp;
    if (!op || (cp == 2 && op == 1)) {
      if (!cp && (ct || !cond)) return 0;
      flags |= !cp ? AIR_E2K_D_IBRANCH : op ? AIR_E2K_D_LDISP : AIR_E2K_D_DISP;
      int64_t delta = cs0 & 0x0fffffffu;
      if (delta & 0x08000000) delta -= 0x10000000;
      d[AIR_E2K_DEC_DELTA] = (uint64_t)(delta * 8);
    } else if (!cp && op == 1) {
      flags |= AIR_E2K_D_PREF;
      /* R_E2K_PREF is relative to the containing 128-byte half-line,
       * not the exact IP used by DISP. It does not create a CFG edge. */
      int64_t delta = (cs0 >> 4) & 0xffffffu;
      if (delta & 0x800000) delta -= 0x1000000;
      d[AIR_E2K_DEC_DELTA] = (uint64_t)(delta * 128);
    } else if (cp && op == 2) {
      flags |= AIR_E2K_D_SDISP;
      d[AIR_E2K_DEC_DELTA] = cs0 & 31;
    } else if (cs0 == 0xf0000000u) flags |= AIR_E2K_D_RETURN;
    else flags |= AIR_E2K_D_UNKNOWN;
  }
  if (hs & (1u << 15)) {
    switch (cs1 >> 28) {
    case 0: case 1:
      if (!words) return 0;
      flags |= AIR_E2K_D_WD;
      d[AIR_E2K_DEC_WD] = get32(end - 4);
      if (cs1 >> 28) flags |= AIR_E2K_D_UNKNOWN;
      break;
    case 3: flags |= AIR_E2K_D_WAIT; break;
    case 4: break; /* setbn without setwd */
    case 5:
      flags = (flags & ~AIR_E2K_D_CT) | AIR_E2K_D_CALL;
      d[AIR_E2K_DEC_WBS] = cs1 & 127;
      if (!ct || ((cs1 >> 7) & 7)) flags |= AIR_E2K_D_UNKNOWN;
      break;
    case 6: flags |= AIR_E2K_D_MAS; break;
    default: flags |= AIR_E2K_D_UNKNOWN; break;
    }
    if ((cs1 >> 28) <= 1 || (cs1 >> 28) == 4) {
      if (cs1 & (1u << 26)) {
        flags |= AIR_E2K_D_BN;
        d[AIR_E2K_DEC_BN] = cs1 & 0x3ffff;
      }
      if (cs1 & (1u << 27)) flags |= AIR_E2K_D_UNKNOWN;
    }
  }
  unsigned npls = (hs >> 18) & 3;
  if (npls > 1) flags |= AIR_E2K_D_UNKNOWN;
  else if (npls == 1) {
    /* PLS0 sits immediately after CDS from the end of the packet (end points
     * right before PLS0). Recognize standard ELP0/ELP1 (%predN) + landp/andp
     * with vdst=1. */
    uint32_t pls0 = get32(end);
    unsigned elp0 = (pls0 >> 24) & 0x7fu, elp1 = (pls0 >> 16) & 0x7fu;
    unsigned opc = (pls0 >> 14) & 3u, vdst = (pls0 >> 5) & 1u;
    if ((elp0 >> 5) == 3u && (elp1 >> 5) == 3u && opc <= 1u && vdst)
      flags |= AIR_E2K_D_PLS;
    else
      flags |= AIR_E2K_D_UNKNOWN;
  }
  d[AIR_E2K_DEC_FLAGS] = flags;
  return 1;
}

size_t air_e2k_decode(const uint8_t *pc, size_t available, uint64_t *out) {
  if (!pc || !out || available < 8) return 0;
  uint32_t hs = get32(pc);
  unsigned words = 2 * (1 + ((hs >> 4) & 7)), mid = (hs & 15) + 1;
  unsigned channels = hs >> 26, ext = (hs >> 20) & 63;
  unsigned cds = (hs >> 16) & 3, pls = (hs >> 18) & 3;
  unsigned ss = (hs >> 12) & 1, cs0 = (hs >> 14) & 1, cs1 = (hs >> 15) & 1;
  unsigned front = 1 + ss + pop6(channels) + cs0 + cs1;
  if (4 * words > available || mid + cds + pls > words || (hs & 0x800) ||
      (ext & ~channels) || (mid != front && !(mid == front + 1 && (ext & 0x24)))) {
    /* 16-byte APB program entry (fapb ct=1, abs=0): mid==1 with bit 31 set
     * cannot be a valid wide instruction (front >= 2). Recognize it cleanly
     * like MCST objdump's print_apb_instr so AOT text audits walk past .Lapb. */
    if (available >= 16 && mid == 1 && (hs & 0x80000000u) && !(hs & 0x40000000u)) {
      unsigned fmt0 = (hs >> 25) & 7u, asz0 = (hs >> 5) & 7u, abs0 = hs & 31u;
      uint32_t aps1 = get32(pc + 8);
      unsigned fmt1 = (aps1 >> 25) & 7u;
      int ok0 = fmt0 >= 1u && fmt0 <= 5u && asz0 >= 1u && asz0 <= 5u && abs0 == 0u;
      int ok1 = aps1 == 0u || (!(aps1 & 0x40000000u) && fmt1 >= 1u && fmt1 <= 5u);
      if (ok0 && ok1) {
        memset(out, 0, AIR_E2K_DEC_WORDS * sizeof(uint64_t));
        out[AIR_E2K_DEC_HS] = hs;
        out[AIR_E2K_DEC_CS0] = get32(pc + 4);
        out[AIR_E2K_DEC_CS1] = aps1;
        out[AIR_E2K_DEC_WD] = get32(pc + 12);
        out[AIR_E2K_DEC_FLAGS] = AIR_E2K_D_APB;
        return 16;
      }
    }
    return 0;
  }

  /* Validate both boundaries before consulting literals. ALES2/5, unlike
   * the other extensions, share an optional full word *before* CS1 on v4+.
   * For all other ALES the upper half of the first word comes first. */
  uint64_t d[AIR_E2K_DEC_WORDS] = {0};
  uint16_t ales[6] = {0};
  d[AIR_E2K_DEC_HS] = hs;
  d[AIR_E2K_DEC_NOPS] = (hs >> 7) & 7;
  d[AIR_E2K_DEC_CHANNELS] = channels;
  d[AIR_E2K_DEC_ALES] = ext;
  unsigned i = 1;
  if (ss) d[AIR_E2K_DEC_SS] = get32(pc + 4*i++);
  for (unsigned ch = 0; ch < 6; ++ch)
    if (channels & (1u << ch))
      d[AIR_E2K_DEC_HEADER + ch * AIR_E2K_DEC_STRIDE + AIR_E2K_DEC_ALS] = get32(pc + 4*i++);
  if (cs0) d[AIR_E2K_DEC_CS0] = get32(pc + 4*i++);
  uint32_t pair = mid == front ? 0x01c001c0u : get32(pc + 4*i++);
  if (ext & 4) ales[2] = (uint16_t)(pair >> 16);
  if (ext & 32) ales[5] = (uint16_t)pair;
  if (cs1) d[AIR_E2K_DEC_CS1] = get32(pc + 4*i++);
  unsigned aa = (d[AIR_E2K_DEC_SS] & (1u << 20)) ? 0 : (unsigned)(d[AIR_E2K_DEC_SS] >> 12) & 15;
  unsigned halves = pop6(ext & 0x1b) + pop6(aa) + !!(aa & 3) + !!(aa & 12);
  unsigned bottom = mid + (halves + 1) / 2;
  if (bottom + cds + pls > words) return 0;
  unsigned h = 0;
  for (unsigned ch = 0; ch < 6; ++ch) {
    if (!(ext & 0x1b & (1u << ch))) continue;
    uint32_t v = get32(pc + 4*(mid + h/2));
    ales[ch] = (uint16_t)(v >> ((h & 1) ? 0 : 16));
    ++h;
  }
  unsigned literals = words - bottom - cds - pls;
  const uint8_t *end = pc + 4*(words - cds - pls);
  if (!decode_control(d, end, literals)) return 0;
  for (unsigned ch = 0; ch < 6; ++ch)
    if ((channels & (1u << ch)) && !decode_als(d, ch, ales[ch], end, literals)) return 0;
  for (unsigned j = 0; j < cds; ++j) {
    uint32_t pair = get32(pc + 4*(words - 1 - j));
    decode_cds(d, pair >> 16);
    decode_cds(d, pair & 0xffffu);
  }
  memcpy(out, d, sizeof(d));
  return 4 * words;
}
