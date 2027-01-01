/* ---- IBM Z / s390x machine model (z15 / z16 Telum / z17 Telum II) ---- */
static const AirSchedOpCost sched_costs_s390x[AIR_OP_COUNT] = {
  [AIR_ARG] = {1, 1, 1, UNIT_ALU}, [AIR_IMM] = {1, 1, 1, UNIT_ALU},
  [AIR_COPY] = {1, 1, 1, UNIT_ALU}, [AIR_FRAME_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_DATA_ADDR] = {1, 1, 1, UNIT_ALU}, [AIR_SHORT_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_LADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_ADD] = {1, 1, 1, UNIT_ALU}, [AIR_SUB] = {1, 1, 1, UNIT_ALU},
  [AIR_AND] = {1, 1, 1, UNIT_ALU}, [AIR_OR] = {1, 1, 1, UNIT_ALU},
  [AIR_XOR] = {1, 1, 1, UNIT_ALU}, [AIR_NEG] = {1, 1, 1, UNIT_ALU},
  [AIR_BNOT] = {2, 2, 2, UNIT_ALU}, [AIR_SEXT] = {1, 1, 1, UNIT_ALU},
  [AIR_ZEXT] = {1, 1, 1, UNIT_ALU}, [AIR_SHL] = {1, 1, 1, UNIT_ALU},
  [AIR_SHR] = {1, 1, 1, UNIT_ALU}, [AIR_SAR] = {1, 1, 1, UNIT_ALU},
  [AIR_ZERO] = {2, 2, 2, UNIT_ALU}, [AIR_ICMP] = {2, 2, 2, UNIT_ALU},
  [AIR_SELECT] = {1, 2, 1, UNIT_ALU}, /* z196+ LOCGR / z13+ LOCGHI */
  [AIR_MUL] = {5, 4, 1, UNIT_ALU}, /* MSGR / MSGRK */
  [AIR_UMULHI] = {7, 8, 2, UNIT_ALU}, /* MLGR (even-odd pair) */
  [AIR_SDIV] = {28, 48, 2, UNIT_ALU}, [AIR_UDIV] = {28, 48, 2, UNIT_ALU},
  [AIR_SMOD] = {28, 48, 2, UNIT_ALU}, [AIR_UMOD] = {28, 48, 2, UNIT_ALU},
  [AIR_LOAD] = {4, 2, 1, UNIT_MEM}, /* LG / L / LMG */
  [AIR_STORE] = {1, 2, 1, UNIT_MEM}, /* STG / ST / STMG */
  [AIR_VGET] = {4, 2, 1, UNIT_MEM}, [AIR_VSET] = {1, 2, 1, UNIT_MEM},
  [AIR_SEG_LOAD] = {2, 2, 2, UNIT_ALU}, /* EAR a2:a3 / a4:a5 zero-memory Fs/Gs */
  [AIR_PREFETCH] = {1, 2, 1, UNIT_MEM}, /* PFD 0xE336 */
  [AIR_ATOMIC_RMW] = {10, 24, 2, UNIT_MEM}, /* LAAG / LAN / LAO / LAX */
  [AIR_ATOMIC_CAS] = {12, 28, 2, UNIT_MEM}, /* CSG */
  [AIR_BITOP] = {6, 8, 2, UNIT_MEM}, [AIR_BOUNDS_CHECK] = {1, 2, 1, UNIT_ALU},
  [AIR_CALL] = {8, 4, 2, UNIT_ALU}, /* BRASL / BASR (+ BPP) */
  [AIR_FADD] = {6, 2, 1, UNIT_FP}, [AIR_FSUB] = {6, 2, 1, UNIT_FP},
  [AIR_FMUL] = {6, 2, 1, UNIT_FP}, [AIR_FMA] = {6, 2, 1, UNIT_FP}, /* MADBR */
  [AIR_FDIV] = {24, 36, 1, UNIT_FP}, [AIR_FSQRT] = {30, 44, 1, UNIT_FP},
  [AIR_FNEG] = {2, 2, 1, UNIT_FP}, [AIR_FABS] = {2, 2, 1, UNIT_FP},
  [AIR_FCMP] = {4, 2, 2, UNIT_FP}, [AIR_I2F] = {6, 4, 1, UNIT_FP},
  [AIR_U2F] = {6, 4, 1, UNIT_FP}, [AIR_F2I] = {6, 4, 1, UNIT_FP},
  [AIR_F2U] = {6, 4, 1, UNIT_FP}, [AIR_FCONVERT] = {6, 2, 1, UNIT_FP},
  [AIR_BITCAST_I2F] = {4, 2, 1, UNIT_FP}, [AIR_BITCAST_F2I] = {4, 2, 1,
    UNIT_FP},
  [AIR_V128_LOAD] = {4, 2, 1, UNIT_MEM}, [AIR_V128_STORE] = {2, 2, 1, UNIT_MEM},
  [AIR_V128_BIN_RR] = {2, 2, 1, UNIT_FP}, [AIR_V128_LANE_RR] = {4, 2, 1,
    UNIT_FP},
  [AIR_V128_SPLAT_RR] = {2, 2, 1, UNIT_FP}, [AIR_V128_BIN_MEM] = {6, 4, 2,
    UNIT_MEM},
  [AIR_V128_LANE_MEM] = {6, 4, 2, UNIT_MEM}, [AIR_V128_FMA_ACCUM_MEM] = {8, 4,
    3, UNIT_MEM},
  [AIR_MEMCPY_SMALL] = {4, 4, 2, UNIT_MEM}, /* VLM+VSTM on VX / MVC */
  [AIR_MEMSET_SMALL] = {4, 4, 1, UNIT_MEM}, /* XC / MVI+MVC */
  [AIR_MEMCMP_SMALL] = {4, 4, 1, UNIT_MEM}, /* CLC */
  [AIR_MEMCHR] = {6, 8, 4, UNIT_MEM}, /* VLBB+LCBB+VFEEB / SRST */
  [AIR_STRLEN] = {6, 8, 4, UNIT_MEM}, /* VLBB+LCBB+VFENEZB / SRST */

  [AIR_GF2P8AFFINE] = {12, 16, 4, UNIT_ALU},
  [AIR_CLMUL] = {5, 4, 1, UNIT_FP}, /* hardware VGFMG 0xE7B4 */
  [AIR_BYTE_XLAT] = {4, 4, 2, UNIT_MEM}, /* hardware TR 0xDC (256B/insn) */
  [AIR_BYTE_SCAN_LUT] = {4, 4, 2, UNIT_MEM}, /* hardware EXRL+TRT 0xDD (256B/insn) */
  [AIR_CUSE] = {6, 6, 2, UNIT_MEM}, /* hardware CUSE 0xB257 */
  [AIR_STRCPY] = {4, 4, 2, UNIT_MEM}, /* hardware MVST 0xB255 */
  [AIR_BLIT_KEY8] = {4, 4, 2, UNIT_MEM}, /* 32B/iter VX VLM+VCEQB+VSEL+VSTM */
};

static const AirSchedOpCost sched_mode_s390x[AIR_MODE_COST_COUNT] = {
  [AIR_WORD_OP_POPCNT]={2,2,1,UNIT_ALU}
};
