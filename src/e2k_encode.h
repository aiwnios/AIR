#ifndef AIR_E2K_ENCODE_H
#define AIR_E2K_ENCODE_H

#include <stddef.h>
#include <stdint.h>

#ifndef AIR_EXPERIMENTAL_E2K_PACKED
#define AIR_EXPERIMENTAL_E2K_PACKED 1
#endif

/* Internal little-endian e2k64 VLIW encoder. All operations here have an
 * Elbrus-v3 encoding; no host compiler or target bitfield layout is assumed.
 * Keep raw register bytes separate from scheduler physical identities. */
enum {
  AIR_E2K_BUNDLE_MAX = 64,
  AIR_E2K_INVALID = 256,
  AIR_E2K_ALWAYS = 1u << 5,
  AIR_E2K_NOT_LOOP_END = 5u << 5,
  AIR_E2K_SR_LSR = 0x83,
  AIR_E2K_SR_LSR1 = 0xc3,
  AIR_E2K_EMPTY = 0xdf,
  AIR_E2K_MAS_DAM_CHECK = 0x03,
  AIR_E2K_MAS_DAM_LOCK = 0x04,
  AIR_E2K_MAS_DAM_INV = 0x1f,
  AIR_E2K_MAS_L1_BYPASS = 0x20,
  AIR_E2K_MAS_AAURW = 0x3f,
  AIR_E2K_MAS_NONTEMP = 0x60,
  AIR_E2K_MOVA_B = 1,
  AIR_E2K_MOVA_H = 2,
  AIR_E2K_MOVA_W = 3,
  AIR_E2K_MOVA_D = 4,
  AIR_E2K_MOVA_QP = 7
};

static inline unsigned air_e2k_aad(unsigned d) { return (d & 31u) << 11; }
static inline unsigned air_e2k_aaind(unsigned m) { return ((m & 15u) << 7) | 0x08u; }
static inline unsigned air_e2k_aaincr(unsigned m) { return ((m & 7u) << 7) | 0x0cu; }
static inline unsigned air_e2k_aasti(unsigned m) { return ((m & 15u) << 7) | 0x04u; }
static inline unsigned air_e2k_aabf(unsigned m) { return ((m & 15u) << 7) | 0x30u; }

static inline unsigned air_e2k_r(unsigned n) { return n < 64 ? 0x80 + n : AIR_E2K_INVALID; }
static inline unsigned air_e2k_b(unsigned n) { return n < 128 ? n : AIR_E2K_INVALID; }
static inline unsigned air_e2k_g(unsigned n) { return n < 32 ? 0xe0 + n : AIR_E2K_INVALID; }
static inline unsigned air_e2k_u5(unsigned n) { return n < 32 ? 0xc0 + n : AIR_E2K_INVALID; }
static inline unsigned air_e2k_pred(unsigned n, unsigned invert) {
  return n < 32 && invert <= 1 ? ((2u + invert) << 5) | n : AIR_E2K_INVALID;
}
/* Type-9 ctcond (%MLOCK || [~]%cmpN) for same-bundle integer compare + ibranch.
 * Legal channels: ALC 0, 1, 3, 4 (0-cycle wait when not taken, v3+). */
static inline unsigned air_e2k_cmp_cond(unsigned ch, unsigned invert) {
  if ((ch != 0 && ch != 1 && ch != 3 && ch != 4) || invert > 1) return AIR_E2K_INVALID;
  return (9u << 5) | ((ch - (ch >= 3)) << 1) | invert;
}

typedef struct {
  uint64_t value;
  unsigned kind; /* 0: encoded register, 1: immediate, 2: private 64-bit literal */
} AirE2kOperand;

static inline AirE2kOperand air_e2k_reg(unsigned reg) {
  AirE2kOperand x = {reg, 0};
  return x;
}
static inline AirE2kOperand air_e2k_imm(uint64_t value) {
  AirE2kOperand x = {value, 1};
  return x;
}
/* Use this rather than imm(0) for a late-bound pointer: it cannot shrink
 * or alias another instruction's literal, even if the addends are equal. */
static inline AirE2kOperand air_e2k_literal64(uint64_t value) {
  AirE2kOperand x = {value, 2};
  return x;
}

typedef enum {
  AIR_E2K_ADDS, AIR_E2K_ADDD, AIR_E2K_SUBS, AIR_E2K_SUBD,
  AIR_E2K_ANDS, AIR_E2K_ANDD, AIR_E2K_ANDNS, AIR_E2K_ANDND,
  AIR_E2K_ORS, AIR_E2K_ORD, AIR_E2K_ORNS, AIR_E2K_ORND,
  AIR_E2K_XORS, AIR_E2K_XORD, AIR_E2K_XORNS, AIR_E2K_XORND,
  AIR_E2K_SHLS, AIR_E2K_SHLD, AIR_E2K_SHRS, AIR_E2K_SHRD,
  AIR_E2K_SARS, AIR_E2K_SARD, AIR_E2K_SCLS, AIR_E2K_SCLD,
  AIR_E2K_SCRS, AIR_E2K_SCRD, AIR_E2K_GETFS, AIR_E2K_GETFD,
  AIR_E2K_GETFZS, AIR_E2K_GETFZD,
  AIR_E2K_SXT, AIR_E2K_MERGES, AIR_E2K_MERGED,
  AIR_E2K_MULS, AIR_E2K_MULD, AIR_E2K_UMULX, AIR_E2K_SMULX,
  AIR_E2K_UMULHD, AIR_E2K_SMULHD,
  AIR_E2K_UDIVS, AIR_E2K_UDIVD, AIR_E2K_SDIVS, AIR_E2K_SDIVD,
  AIR_E2K_LDB, AIR_E2K_LDH, AIR_E2K_LDW, AIR_E2K_LDD,
  AIR_E2K_STB, AIR_E2K_STH, AIR_E2K_STW, AIR_E2K_STD,
  AIR_E2K_CMPESB, AIR_E2K_CMPEDB, AIR_E2K_CMPBSB, AIR_E2K_CMPBDB,
  AIR_E2K_CMPBESB, AIR_E2K_CMPBEDB, AIR_E2K_CMPLSB, AIR_E2K_CMPLDB,
  AIR_E2K_CMPLESB, AIR_E2K_CMPLEDB, AIR_E2K_CMPANDESB, AIR_E2K_CMPANDEDB,
  AIR_E2K_FADDS, AIR_E2K_FADDD, AIR_E2K_FSUBS, AIR_E2K_FSUBD,
  AIR_E2K_FMULS, AIR_E2K_FMULD, AIR_E2K_FMINS, AIR_E2K_FMIND,
  AIR_E2K_FMAXS, AIR_E2K_FMAXD, AIR_E2K_FDIVS, AIR_E2K_FDIVD,
  AIR_E2K_FSQRTS, AIR_E2K_FSQRTID, AIR_E2K_FSQRTTD,
  AIR_E2K_FCMPEQSB, AIR_E2K_FCMPEQDB, AIR_E2K_FCMPNEQSB, AIR_E2K_FCMPNEQDB,
  AIR_E2K_FCMPLTSB, AIR_E2K_FCMPLTDB, AIR_E2K_FCMPLESB, AIR_E2K_FCMPLEDB,
  AIR_E2K_FCMPUODSB, AIR_E2K_FCMPUODDB,
  AIR_E2K_ISTOFS, AIR_E2K_ISTOFD, AIR_E2K_IDTOFS, AIR_E2K_IDTOFD,
  AIR_E2K_FSTOISTR, AIR_E2K_FSTOIDTR, AIR_E2K_FDTOISTR, AIR_E2K_FDTOIDTR,
  AIR_E2K_FSTOFD, AIR_E2K_FDTOFS,
  AIR_E2K_MOVTD, AIR_E2K_GETSP, AIR_E2K_RRD_IP, AIR_E2K_RWD,
  AIR_E2K_POPCNTS, AIR_E2K_POPCNTD, AIR_E2K_LZCNTS, AIR_E2K_LZCNTD,
  AIR_E2K_BITREVS, AIR_E2K_BITREVD,
  AIR_E2K_QPPACKDL, AIR_E2K_QPSWITCHD,
  AIR_E2K_QPAND, AIR_E2K_QPANDN, AIR_E2K_QPOR, AIR_E2K_QPXOR,
  AIR_E2K_QPCMPEQB, AIR_E2K_QPSGN2MSKB,
#if AIR_EXPERIMENTAL_E2K_PACKED
  AIR_E2K_LDQP, AIR_E2K_STQP,
  AIR_E2K_QPADDB, AIR_E2K_QPADDH, AIR_E2K_QPADDW, AIR_E2K_QPADDD,
  AIR_E2K_QPSUBB, AIR_E2K_QPSUBH, AIR_E2K_QPSUBW, AIR_E2K_QPSUBD,
#endif
  AIR_E2K_OPCODE_COUNT
} AirE2kOpcode;

/* Zero-initialize for a new packet. Treat fields as private. Value copies
 * permit scheduler trial placements; rejected edits never change a packet. */
typedef struct {
  uint64_t literals[6];
  uint32_t als[6], ss, cs0, cs1, wd, pls[3];
  uint8_t conditions[6];
  uint8_t channels, ales, loads, stores, wide, reloc;
  uint8_t merges, based, prepare, flags, nops, npls;
  uint8_t ales_02c0; /* Channels needing 0x02c0 ALES (v4+ ALC2/5 FP, v5 QP). */
  uint8_t loop_mode, aa_mask;
  uint8_t aa_dst[4];
  uint16_t aa_op[4];
} AirE2kBundle;

unsigned air_e2k_channels(AirE2kOpcode op);
/* v4+/v5 (E8C2) widens FADD/FSUB/FMUL to all 6 channels (0x3f). */
unsigned air_e2k_channels_iset(AirE2kOpcode op, unsigned iset);
/* Channel 0..5. For stores dst is the data register. For compares dst is
 * a predicate number. Unary instructions require src1=0, their operand
 * in src2. RRD_IP additionally requires src2=air_e2k_imm(0). */
int air_e2k_add(AirE2kBundle *b, unsigned channel, AirE2kOpcode op, unsigned dst,
                unsigned src1, AirE2kOperand src2);
int air_e2k_predicate(AirE2kBundle *b, unsigned channel, unsigned pred, unsigned invert);
/* Mark an already-placed non-store, non-movtd ALS operation speculative (,sm). */
int air_e2k_speculative(AirE2kBundle *b, unsigned channel);
/* Combine two predicate registers in PLS0 (zero ALU slots):
 * %pred[dst] = (neg0 ? ~%pred[p0] : %pred[p0]) && (neg1 ? ~%pred[p1] : %pred[p1]).
 * Uses ELP0 -> @p0, ELP1 -> @p1, CLP0 landp @p0, @p1, @p4 with vdst=1 -> %pred[dst]. */
int air_e2k_landp(AirE2kBundle *b, unsigned dst, unsigned p0, unsigned neg0,
                  unsigned p1, unsigned neg1);
/* 3-way and 4-way 2-level predicate trees in PLS0..PLS2 (1 cycle, zero ALCs):
 * landp3: %pred[dst] = (c0 && c1) && c2 (uses PLS0 + PLS1).
 * landp4: %pred[dst] = (c0 && c1) && (c2 && c3) (uses PLS0 + PLS1 + PLS2). */
int air_e2k_landp3(AirE2kBundle *b, unsigned dst, unsigned p0, unsigned neg0,
                   unsigned p1, unsigned neg1, unsigned p2, unsigned neg2);
int air_e2k_landp4(AirE2kBundle *b, unsigned dst, unsigned p0, unsigned neg0,
                   unsigned p1, unsigned neg1, unsigned p2, unsigned neg2,
                   unsigned p3, unsigned neg3);
/* If the predicate is true take src2, else src1. */
int air_e2k_merge(AirE2kBundle *b, unsigned channel, AirE2kOpcode op, unsigned dst,
                  unsigned src1, AirE2kOperand src2, unsigned pred, unsigned invert);

/* All WD/BN and call window dimensions use PAIRS of GPRs. The rotating
 * span is rsz+1 pairs; %b sees the old base on real hardware in the
 * packet containing setbn, so that combination is rejected. */
int air_e2k_setwd(AirE2kBundle *b, unsigned wsz, unsigned nfx, unsigned dbl);
int air_e2k_setbn(AirE2kBundle *b, unsigned rbs, unsigned rsz, unsigned rcur);
int air_e2k_nop(AirE2kBundle *b, unsigned cycles);
int air_e2k_ipd(AirE2kBundle *b, unsigned depth);
/* Delta in BYTES from this wide instruction's start. Control conditions:
 * AIR_E2K_ALWAYS or air_e2k_pred(n, invert). Prepare in an earlier packet
 * than the transfer using it. CALL is for the native ABI, not guest jumps. */
int air_e2k_disp(AirE2kBundle *b, unsigned ctpr, int64_t delta);
int air_e2k_ldisp(AirE2kBundle *b, int64_t delta);
int air_e2k_movtd(AirE2kBundle *b, unsigned ctpr, AirE2kOperand target);
int air_e2k_return(AirE2kBundle *b);
int air_e2k_ct(AirE2kBundle *b, unsigned ctpr, unsigned condition);
/* Hardware-counted loop backedge: ct %ctpr ? %NOT_LOOP_END; alc alcf=0, alct=1. */
int air_e2k_ct_loop(AirE2kBundle *b, unsigned ctpr);
int air_e2k_ct_loop_ex(AirE2kBundle *b, unsigned ctpr, unsigned alcf);
int air_e2k_loop_mode(AirE2kBundle *b);
int air_e2k_bap(AirE2kBundle *b);
int air_e2k_aaurw(AirE2kBundle *b, unsigned channel, int is64, unsigned src_reg,
                  unsigned aa_sel);
int air_e2k_mova(AirE2kBundle *b, unsigned aa_ch, unsigned fmt, unsigned area,
                 unsigned ind_bytes, unsigned am, unsigned dst);
uint32_t air_e2k_fapb(unsigned ct_or_dpl, unsigned fmt, unsigned mrng,
                      unsigned aad, unsigned incr, unsigned ind,
                      unsigned asz, unsigned abs);
void air_e2k_pack_apb(uint8_t out[16], uint32_t aps0, uint32_t disp0,
                      uint32_t aps1, uint32_t disp1);
int air_e2k_call(AirE2kBundle *b, unsigned ctpr, unsigned wbs, unsigned condition);
int air_e2k_ibranch(AirE2kBundle *b, int64_t delta, unsigned condition);

/* Per-channel 7-bit MAS modifier in CS1 (ALC0/2/3/5), plus DAM table clear
 * (mmurw,{2,5} %zero_reg, %dam_inv -> std,{2,5} 0, 0, %zero_reg, mas=0x1f). */
int air_e2k_mas(AirE2kBundle *b, unsigned channel, unsigned mas);
int air_e2k_dam_inv(AirE2kBundle *b, unsigned channel, unsigned zero_reg);

/* Standalone MAS packets for the atomic retry loop. Start with a zeroed
 * packet and do not schedule other memory operations between them.
 * Unlock and its %MLOCK retry branch must be in the same packet. */
int air_e2k_lock(AirE2kBundle *b, AirE2kOpcode op, unsigned dst, unsigned base, unsigned wait);
int air_e2k_unlock(AirE2kBundle *b, AirE2kOpcode op, unsigned src, unsigned base, int64_t delta);

/* Returns bytes (8..64) or zero. Pass NULL out to query size. An invalid
 * request, including insufficient capacity, leaves out untouched. */
size_t air_e2k_pack(const AirE2kBundle *b, uint8_t *out, size_t capacity);
/* Location of a private 64-bit literal's high word, relative to the HS.
 * Zero means not such a literal. The low word follows at offset+4. */
size_t air_e2k_literal_offset(const AirE2kBundle *b, unsigned channel);
void air_e2k_write_literal64(uint8_t *site, uint64_t value);
int air_e2k_patch_disp(uint8_t *packet, size_t available, int64_t delta);
/* BPF JIT's conservative MCSTBug 146897 workaround for jump targets and
 * the instruction following a native call. Assumes 8-byte alignment. */
size_t air_e2k_target_padding(uintptr_t address);
int air_e2k_pad(uint8_t *site, size_t n);

#endif
