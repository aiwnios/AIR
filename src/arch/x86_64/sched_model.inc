/* ---- Agner-derived x64 machine model ---- */
/* Source: Agner Fog, "Instruction tables" (2025-09-20), AMD Zen 4 section
 * (the host this compiler is tuned on). Each row is the dominating x64
 * instruction(s) the AIR opcode lowers to; lat = dependency latency in
 * cycles, rtq = reciprocal throughput in quarter cycles (4 = one per
 * cycle), uops = macro-ops, unit = execution class. Unlisted opcodes keep
 * the scalar class model above. Intel Skylake rows agree for the scalar
 * ALU/load/FP-add cases; they differ mainly on DIV r64 (26 vs 10-18) and
 * SQRTSD (18 vs 21), which is why the table names one core explicitly. */
static const AirSchedOpCost agner_x64[AIR_OP_COUNT] = {
  /* Moves, immediates, address materialisation (MOV r,r / r,i / LEA). */
  [AIR_ARG] = {1, 1, 1, UNIT_ALU},
  [AIR_IMM] = {1, 1, 1, UNIT_ALU},
  [AIR_COPY] = {1, 1, 1, UNIT_ALU},
  [AIR_PIN_GET] = {1, 1, 1, UNIT_ALU},
  [AIR_PIN_SET] = {1, 1, 1, UNIT_ALU},
  [AIR_FRAME_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_PIN_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_DATA_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_SHORT_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_LADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_X64_ABS_ADDR32] = {1, 1, 1, UNIT_ALU},
  /* Integer ALU (ADD/SUB/AND/OR/XOR/NEG/NOT, MOVSX/MOVZX). */
  [AIR_ADD] = {1, 1, 1, UNIT_ALU},
  [AIR_SUB] = {1, 1, 1, UNIT_ALU},
  [AIR_AND] = {1, 1, 1, UNIT_ALU},
  [AIR_OR] = {1, 1, 1, UNIT_ALU},
  [AIR_XOR] = {1, 1, 1, UNIT_ALU},
  [AIR_NEG] = {1, 1, 1, UNIT_ALU},
  [AIR_BNOT] = {1, 1, 1, UNIT_ALU},
  [AIR_SEXT] = {1, 1, 1, UNIT_ALU},
  [AIR_ZEXT] = {1, 1, 1, UNIT_ALU},
  /* TEST+SETcc, CMP+SETcc, CMOVcc. */
  [AIR_ZERO] = {2, 2, 2, UNIT_ALU},
  [AIR_ICMP] = {2, 2, 2, UNIT_ALU},
  [AIR_SELECT] = {1, 2, 1, UNIT_ALU},
  /* SHL/SHR/SAR r,i or r,CL. */
  [AIR_SHL] = {1, 2, 1, UNIT_ALU},
  [AIR_SHR] = {1, 2, 1, UNIT_ALU},
  [AIR_SAR] = {1, 2, 1, UNIT_ALU},
  /* IMUL r64; MUL r64 for the high half. */
  [AIR_MUL] = {3, 4, 1, UNIT_ALU},
  [AIR_UMULHI] = {3, 4, 2, UNIT_ALU},
  /* DIV/IDIV/MOD r64: latency 10-18, throughput 7-12; 64-bit worst case. */
  [AIR_SDIV] = {18, 32, 2, UNIT_ALU},
  [AIR_UDIV] = {18, 32, 2, UNIT_ALU},
  [AIR_SMOD] = {18, 32, 2, UNIT_ALU},
  [AIR_UMOD] = {18, 32, 2, UNIT_ALU},
  /* MOV r,[m] / MOV [m],r; VGET/VSET are the same slot traffic. */
  [AIR_LOAD] = {4, 2, 1, UNIT_MEM},
  [AIR_STORE] = {1, 2, 1, UNIT_MEM},
  [AIR_VGET] = {4, 2, 1, UNIT_MEM},
  [AIR_VSET] = {1, 2, 1, UNIT_MEM},
  [AIR_SEG_LOAD] = {4, 2, 1, UNIT_MEM},
  [AIR_X64_SEG_LOAD] = {4, 2, 1, UNIT_MEM},
  [AIR_X64_SEG_STORE] = {1, 2, 1, UNIT_MEM},
  [AIR_X64_ATOMIC_LOAD] = {4, 2, 1, UNIT_MEM},
  /* LOCK XADD / LOCK CMPXCHG / XCHG m / BT m. */
  [AIR_ATOMIC_RMW] = {8, 32, 4, UNIT_MEM},
  [AIR_ATOMIC_CAS] = {10, 36, 6, UNIT_MEM},
  [AIR_X64_ATOMIC_EXCHANGE] = {8, 32, 2, UNIT_MEM},
  [AIR_BITOP] = {7, 12, 2, UNIT_MEM},
  /* CMP+Jcc. */
  [AIR_BOUNDS_CHECK] = {1, 2, 1, UNIT_ALU},
  /* CALL near: 2 macro-ops, 2/cycle; long result latency. */
  [AIR_CALL] = {10, 8, 2, UNIT_ALU},
  /* BSF plus zero repair; BSR/TZCNT/BMI; CRC32 r,r. */
  [AIR_X64_BMI] = {1, 1, 1, UNIT_ALU},
  [AIR_X64_CRC32] = {3, 4, 1, UNIT_ALU},
  [AIR_PREFETCH] = {1, 4, 1, UNIT_MEM}, /* optional non-faulting hint */
  [AIR_X64_PAUSE] = {8, 255, 8, UNIT_ALU}, /* ~65 cycles, capped at 255/4 */
  /* Scalar FP: ADDSD/SUBSD/MULSD, DIVSD, SQRTSD, UCOMISD+SETcc, CVT. */
  [AIR_FADD] = {3, 2, 1, UNIT_FP},
  [AIR_FSUB] = {3, 2, 1, UNIT_FP},
  [AIR_FMUL] = {3, 2, 1, UNIT_FP},
  [AIR_FDIV] = {13, 20, 1, UNIT_FP},
  [AIR_FSQRT] = {21, 32, 1, UNIT_FP},
  [AIR_FNEG] = {1, 1, 1, UNIT_FP},
  [AIR_FABS] = {1, 1, 1, UNIT_FP},
  [AIR_FCMP] = {5, 4, 2, UNIT_FP},
  [AIR_I2F] = {6, 4, 2, UNIT_FP},
  [AIR_U2F] = {6, 4, 2, UNIT_FP},
  [AIR_F2I] = {6, 4, 2, UNIT_FP},
  [AIR_F2U] = {6, 4, 2, UNIT_FP},
  [AIR_FCONVERT] = {3, 2, 1, UNIT_FP},
  [AIR_BITCAST_I2F] = {3, 4, 1, UNIT_FP},
  [AIR_BITCAST_F2I] = {3, 4, 1, UNIT_FP},
  [AIR_FMA] = {4, 2, 1, UNIT_FP},
  /* Vector memory forms (MOVDQA/MOVUPS/PADD/PCMPEQ/PMOVMSKB/PSRLDQ). */
  [AIR_V128_LOAD] = {5, 2, 1, UNIT_MEM},
  [AIR_V128_STORE] = {4, 4, 1, UNIT_MEM},
  [AIR_V128_BIN_RR] = {1, 1, 1, UNIT_FP},
  [AIR_V128_LANE_RR] = {3, 1, 1, UNIT_FP},
  [AIR_V128_SPLAT_RR] = {1, 1, 1, UNIT_FP},
  [AIR_V256_FMADD_RR] = {4, 1, 1, UNIT_FP},
  [AIR_VEC_CMP_MASK] = {4, 2, 1, UNIT_FP},
  [AIR_V128_BIN_MEM] = {5, 2, 1, UNIT_MEM},
  [AIR_X64_V128_MOVEMASK] = {3, 4, 1, UNIT_FP},
  [AIR_X64_V128_SHR_BYTES] = {1, 2, 2, UNIT_FP},
  [AIR_X64_V128_MOVNTDQ] = {4, 4, 1, UNIT_MEM},
  [AIR_V128_LANE_MEM] = {5, 2, 1, UNIT_MEM},
  [AIR_V256_LANE_MEM] = {5, 2, 1, UNIT_MEM},
  [AIR_X64_V256_MOVEMASK] = {3, 4, 1, UNIT_FP},
  [AIR_V128_FMA_ACCUM_MEM] = {5, 2, 1, UNIT_MEM},
  /* Block moves/copies (rep movs/stos or unrolled; size in imm). */
  [AIR_MEMCPY_SMALL] = {5, 12, 5, UNIT_MEM}, /* MOVS: 5 ops, 3/cycle */
  [AIR_MEMSET_SMALL] = {3, 12, 3, UNIT_MEM}, /* STOS: 3 ops, 3/cycle */
  [AIR_MEMCMP_SMALL] = {6, 12, 6, UNIT_MEM}, /* CMPS: 6 ops, 3/cycle */
  [AIR_MEMCHR] = {10, 12, 4, UNIT_MEM}, /* SCAS + loop */
  [AIR_STRLEN] = {10, 12, 4, UNIT_MEM}, /* SCAS + loop */

  [AIR_GF2P8AFFINE] = {4, 4, 1, UNIT_FP}, /* GFNI GF2P8AFFINEQB */
  [AIR_CLMUL] = {6, 4, 1, UNIT_FP}, /* PCLMULQDQ */
  [AIR_BYTE_XLAT] = {8, 12, 4, UNIT_MEM},
  [AIR_BYTE_SCAN_LUT] = {8, 12, 4, UNIT_MEM},
  [AIR_CUSE] = {10, 12, 4, UNIT_MEM},
  [AIR_STRCPY] = {8, 12, 4, UNIT_MEM},
  [AIR_BLIT_KEY8] = {6, 8, 4, UNIT_MEM},
  /* Stack scopes and va_start bookkeeping. */
  [AIR_STACK_SAVE] = {1, 1, 1, UNIT_ALU},
  [AIR_STACK_RESTORE] = {1, 1, 1, UNIT_ALU},
  [AIR_STACK_ALLOC] = {1, 1, 1, UNIT_ALU},
  [AIR_SYSV_VA_START] = {4, 4, 4, UNIT_ALU},
};

/* Word-family operation cost model (explicit BMI CTZ has separate encoding). */
static const AirSchedOpCost agner_mode_x64[AIR_MODE_COST_COUNT] = {
  [AIR_WORD_OP_POPCNT]={3,4,1,UNIT_ALU},[AIR_WORD_OP_CTZ]={2,2,2,UNIT_ALU},
  [AIR_WORD_OP_BSR]={1,1,1,UNIT_ALU},[AIR_WORD_OP_ROR]={1,1,1,UNIT_ALU},
  [AIR_WORD_COST_BMI_CTZ]={1,1,1,UNIT_ALU},
  [AIR_MODE_COST_CMP_LE128]={1,1,1,UNIT_FP},
  [AIR_MODE_COST_CMP_LE256]={1,1,1,UNIT_MEM}
};
