/* Included once for compact encoder descriptors and once for decoder
 * names. Use the same enumerator, width and opcode for both directions.
 * A new instruction should never require a second decode-opcode table. */
#define PAIR(name, mn, code, mask, flags) \
  OP(name##S, mn##s, code, mask, flags | NARROW, 0), \
  OP(name##D, mn##d, code+1, mask, flags, 0)
#define TEST(name, mn, code, condition) \
  OP(name##SB, mn##sb, code, 0x1b, CMP | NARROW, condition), \
  OP(name##DB, mn##db, code+1, 0x1b, CMP, condition)
#define ONE(name, mn, code, mask, flags, ext) OP(name, mn, code, mask, (flags) | UNARY, ext)
  PAIR(AND, and,  0x00, 0x3f, 0), PAIR(ANDN, andn, 0x02, 0x3f, 0),
  PAIR(OR, or,   0x04, 0x3f, 0), PAIR(ORN, orn,  0x06, 0x3f, 0),
  PAIR(XOR, xor,  0x08, 0x3f, 0), PAIR(XORN, xorn, 0x0a, 0x3f, 0),
  OP(SXT, sxt,    0x0c, 0x3f, NARROW, 0), PAIR(MERGE, merge, 0x0e, 0x3f, MERGE),
  PAIR(ADD, add,  0x10, 0x3f, 0), PAIR(SUB, sub, 0x12, 0x3f, 0),
  PAIR(SCL, scl,  0x14, 0x3f, 0), PAIR(SCR, scr, 0x16, 0x3f, 0),
  PAIR(SHL, shl,  0x18, 0x3f, 0), PAIR(SHR, shr, 0x1a, 0x3f, 0),
  PAIR(SAR, sar,  0x1c, 0x3f, 0), PAIR(GETF, getf, 0x1e, 0x3f, 0),
  PAIR(GETFZ, getfz, 0x74, 0x3f, EXT),
  PAIR(MUL, mul,  0x20, 0x1b, EXT),
  OP(UMULX, umulx,  0x22, 0x1b, EXT | NARROW, 0), OP(SMULX, smulx, 0x23, 0x1b, EXT | NARROW, 0),
  OP(UMULHD, umulhd, 0x70, 0x1b, EXT, 0), OP(SMULHD, smulhd, 0x71, 0x1b, EXT, 0),
  PAIR(UDIV, udiv, 0x40, 0x20, 0), PAIR(SDIV, sdiv, 0x42, 0x20, 0),
  OP(LDB, ldb, 0x64, 0x2d, LOAD, 0), OP(LDH, ldh, 0x65, 0x2d, LOAD, 0),
  OP(LDW, ldw, 0x66, 0x2d, LOAD, 0), OP(LDD, ldd, 0x67, 0x2d, LOAD, 0),
  OP(STB, stb, 0x24, 0x24, STORE, 0), OP(STH, sth, 0x25, 0x24, STORE, 0),
  OP(STW, stw, 0x26, 0x24, STORE, 0), OP(STD, std, 0x27, 0x24, STORE, 0),
  TEST(CMPE, cmpe, 0x20, 2), TEST(CMPB, cmpb, 0x20, 1), TEST(CMPBE, cmpbe, 0x20, 3),
  TEST(CMPL, cmpl, 0x20, 6), TEST(CMPLE, cmple, 0x20, 7), TEST(CMPANDE, cmpande, 0x22, 2),
  PAIR(FADD, fadd, 0x30, 0x1b, 0), PAIR(FSUB, fsub, 0x32, 0x1b, 0),
  PAIR(FMIN, fmin, 0x34, 0x1b, 0), PAIR(FMAX, fmax, 0x36, 0x1b, 0),
  PAIR(FMUL, fmul, 0x38, 0x1b, 0), PAIR(FDIV, fdiv, 0x48, 0x20, EXT),
  ONE(FSQRTS, fsqrts, 0x4c, 0x20, EXT | NARROW, 0xc0),
  ONE(FSQRTID, fsqrtid, 0x4d, 0x20, EXT, 0xc0), OP(FSQRTTD, fsqrttd, 0x51, 0x20, EXT, 0),
  TEST(FCMPEQ, fcmpeq, 0x2e, 0), TEST(FCMPLT, fcmplt, 0x2e, 1), TEST(FCMPLE, fcmple, 0x2e, 2),
  TEST(FCMPUOD, fcmpuod, 0x2e, 3), TEST(FCMPNEQ, fcmpneq, 0x2e, 4),
  ONE(ISTOFS, istofs, 0x3c, 0x1b, NARROW, 0xc4), ONE(ISTOFD, istofd, 0x3e, 0x1b, NARROW, 0xc4),
  ONE(IDTOFS, idtofs, 0x3f, 0x1b, 0, 0xc4), ONE(IDTOFD, idtofd, 0x3d, 0x1b, 0, 0xc4),
  ONE(FSTOISTR, fstoistr, 0x3c, 0x1b, NARROW, 0xc2), ONE(FSTOIDTR, fstoidtr, 0x3e, 0x1b, NARROW, 0xc2),
  ONE(FDTOISTR, fdtoistr, 0x3f, 0x1b, 0, 0xc2), ONE(FDTOIDTR, fdtoidtr, 0x3d, 0x1b, 0, 0xc2),
  ONE(FSTOFD, fstofd, 0x3e, 0x1b, NARROW, 0xc6), ONE(FDTOFS, fdtofs, 0x3f, 0x1b, 0, 0xc6),
  ONE(MOVTD, movtd, 0x61, 0x1b, 0, 0xc0), ONE(GETSP, getsp, 0x58, 1, NARROW | EXT, 0xec),
  ONE(RRD_IP, rrd, 0x3f, 1, EXT, 0x81), ONE(RWD, rwd, 0x3d, 1, EXT, 0xc0),
  ONE(POPCNTS, popcnts, 0x66, 0x12, NARROW, 0xc0), ONE(POPCNTD, popcntd, 0x67, 0x12, 0, 0xc0),
  ONE(LZCNTS, lzcnts, 0x64, 0x12, NARROW, 0xc0), ONE(LZCNTD, lzcntd, 0x65, 0x12, 0, 0xc0),
  ONE(BITREVS, bitrevs, 0x26, 0x1b, NARROW, 0xc0), ONE(BITREVD, bitrevd, 0x27, 0x1b, 0, 0xc0),
  /* E2K-v5 128-bit quad-packed pack/bitwise/compare ops (relcc2 binutils-ops.yaml). */
  OP(QPPACKDL, qppackdl, 0x3d, 0x1b, EXT | QP, 0),
  ONE(QPSWITCHD, qpswitchd, 0x3f, 0x1b, EXT | QP, 0xc0),
  OP(QPAND, qpand, 0x08, 0x1b, EXT | QP, 0),
  OP(QPANDN, qpandn, 0x09, 0x1b, EXT | QP, 0),
  OP(QPOR, qpor, 0x0a, 0x1b, EXT | QP, 0),
  OP(QPXOR, qpxor, 0x0b, 0x1b, EXT | QP, 0),
  OP(QPCMPEQB, qpcmpeqb, 0x58, 0x09, EXT | QP, 0),
  ONE(QPSGN2MSKB, qpsgn2mskb, 0x3c, 0x1b, EXT | QP, 0xc0)
#if AIR_EXPERIMENTAL_E2K_PACKED
  /* v5, independently assembled on every legal ALC with the SDK gas.
   * Quad-packed arithmetic owns ALC0/3, not the scalar FP 0/1/3/4 mask. */
  ,OP(LDQP, ldqp, 0x61, 0x2d, EXT | QP | LOAD, 0),
  OP(STQP, stqp, 0x21, 0x24, EXT | QP | STORE, 0),
  OP(QPADDB, qpaddb, 0x48, 0x09, EXT | QP, 0),
  OP(QPADDH, qpaddh, 0x49, 0x09, EXT | QP, 0),
  OP(QPADDW, qpaddw, 0x4e, 0x09, EXT | QP, 0),
  OP(QPADDD, qpaddd, 0x4f, 0x09, EXT | QP, 0),
  OP(QPSUBB, qpsubb, 0x50, 0x09, EXT | QP, 0),
  OP(QPSUBH, qpsubh, 0x51, 0x09, EXT | QP, 0),
  OP(QPSUBW, qpsubw, 0x56, 0x09, EXT | QP, 0),
  OP(QPSUBD, qpsubd, 0x57, 0x09, EXT | QP, 0)
#endif
#undef ONE
#undef TEST
#undef PAIR
